#!/usr/bin/env python3
"""Tests for the MCP server (scripts/firn_mcp.py), spoken to over stdio the way
a client would: handshake, tool list, the catalogue, actions, errors, a
screenshot, and that ending the session leaves no Firn or Xvfb behind.

    python3 scripts/mcp_tests.py [build-dir]

Uses the firn on FIRN_BIN, then the build directory, then PATH, and runs it
headless (a private Xvfb) on Linux. Skips, with status 0, when there is no
firn to test or no way to give it a display.
"""
import base64, json, os, re, shutil, signal, subprocess, sys, tempfile, threading, time

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import drive  # noqa: E402

SERVER = os.path.join(HERE, "firn_mcp.py")
LINUX = sys.platform.startswith("linux")


def find_firn():
    if os.environ.get("FIRN_BIN"):
        return os.environ["FIRN_BIN"]
    build = sys.argv[1] if len(sys.argv) > 1 else os.path.join(drive.ROOT, "build")
    built = drive.binary(build, "app", "firn")
    return built if os.path.isfile(built) else shutil.which("firn")


def alive(pid):
    try:
        os.kill(pid, 0)
    except ProcessLookupError:
        return False
    except PermissionError:
        return True
    if LINUX:   # a zombie is gone in every sense that matters here
        try:
            with open(f"/proc/{pid}/stat") as f:
                return f.read().rsplit(")", 1)[1].split()[0] != "Z"
        except OSError:
            return False
    return True


class Client:
    """A minimal MCP client over the server's stdio."""

    def __init__(self, env):
        self.errlog = tempfile.TemporaryFile(mode="w+")
        self.proc = subprocess.Popen([sys.executable, SERVER], env=env, stdin=subprocess.PIPE,
                                     stdout=subprocess.PIPE, stderr=self.errlog, text=True, bufsize=1)
        self.next_id = 0

    def send(self, msg):
        self.proc.stdin.write(json.dumps(msg) + "\n")
        self.proc.stdin.flush()

    def request(self, method, params=None, timeout=120):
        self.next_id += 1
        rid = self.next_id
        self.send({"jsonrpc": "2.0", "id": rid, "method": method, **({"params": params} if params is not None else {})})
        box = []
        reader = threading.Thread(target=lambda: box.append(self.proc.stdout.readline()), daemon=True)
        reader.start()
        reader.join(timeout)
        assert box and box[0], f"no reply to {method} (stderr: {self.stderr()})"
        reply = json.loads(box[0])
        assert reply.get("id") == rid and reply.get("jsonrpc") == "2.0", reply
        return reply

    def tool(self, name, args=None):
        reply = self.request("tools/call", {"name": name, "arguments": args or {}})
        assert "result" in reply, reply
        return reply["result"]

    def stderr(self):
        self.errlog.seek(0)
        return self.errlog.read()

    def pids(self):
        log = self.stderr()
        firn = [int(p) for p in re.findall(r"started Firn pid (\d+)", log)]
        xvfb = [int(p) for p in re.findall(r"started Xvfb pid (\d+)", log)]
        return firn, xvfb


def text_of(result):
    return result["content"][0]["text"]


passed = 0


def check(cond, what):
    global passed
    assert cond, what
    passed += 1
    print("ok  " + what, flush=True)


def main():
    firn = find_firn()
    if not firn or not os.path.isfile(firn):
        print("skip: no firn program found (set FIRN_BIN or build it)")
        return
    env = dict(os.environ, FIRN_BIN=firn)
    env.pop("FIRN_DRIVE", None)
    if LINUX:
        if shutil.which("Xvfb"):
            env["FIRN_MCP_HEADLESS"] = "1"
        elif not os.environ.get("DISPLAY"):
            print("skip: no display and no Xvfb")
            return
    print(f"testing {SERVER} against {firn}")

    client = Client(env)
    try:
        init = client.request("initialize", {"protocolVersion": "2025-06-18", "capabilities": {},
                                             "clientInfo": {"name": "mcp_tests", "version": "0"}})
        result = init["result"]
        check(result["protocolVersion"] == "2025-06-18" and "tools" in result["capabilities"]
              and result["serverInfo"]["name"] == "firn", "initialize negotiates the requested protocol version")
        client.send({"jsonrpc": "2.0", "method": "notifications/initialized"})
        check(client.request("ping")["result"] == {}, "ping answers")
        check(client.pids() == ([], []), "nothing is started before the first tool call")

        tools = {t["name"]: t for t in client.request("tools/list")["result"]["tools"]}
        check(set(tools) == {"firn_describe", "firn_do", "firn_state", "firn_screenshot"}
              and all(t["inputSchema"]["type"] == "object" and t["description"] for t in tools.values())
              and tools["firn_do"]["inputSchema"]["required"] == ["action"],
              "tools/list offers the four tools with schemas")
        check("firn_describe" in tools["firn_do"]["description"] and "app.batch" in tools["firn_do"]["description"],
              "firn_do points at firn_describe and app.batch")
        check(client.request("tools/call", {"name": "firn_nope", "arguments": {}})["error"]["code"] == -32602,
              "an unknown tool is a protocol error")
        check(client.request("resources/list")["error"]["code"] == -32601, "an unknown method is reported")

        catalogue = json.loads(text_of(client.tool("firn_describe")))
        names = {a["name"] for group in catalogue["actions"].values() for a in group}
        check({"file.new", "file.open", "file.save_as", "generate.image", "draw.rectangle", "app.batch"} <= names
              and "coordinate_system" in catalogue and "draw.rectangle" in catalogue["batch_safe"],
              "firn_describe lists the catalogue grouped by prefix")
        check(all(a["name"].startswith(prefix + ".") for prefix, group in catalogue["actions"].items() for a in group),
              "each group holds its own prefix")
        one = json.loads(text_of(client.tool("firn_describe", {"action": "draw.rectangle"})))
        check(one["name"] == "draw.rectangle" and "x" in one["input_schema"]["properties"],
              "firn_describe with an action returns its input_schema")
        missing = client.tool("firn_describe", {"action": "no.such_action"})
        check(missing.get("isError") is True, "describing an unknown action is a tool error")
        legacy = json.loads(text_of(client.tool("firn_describe", {"legacy": True})))
        check(len(legacy["legacy_commands"]) > 50, "legacy commands are listed on request")

        made = client.tool("firn_do", {"action": "file.new", "args": {"width": 200, "height": 100, "color": "#336699"}})
        check(not made.get("isError") and json.loads(text_of(made))["ok"] is True, "firn_do file.new succeeds")
        state = json.loads(text_of(client.tool("firn_state")))
        check(state["documents"] == 1 and state["image"]["width"] == 200 and state["image"]["height"] == 100,
              "firn_state shows the new document")

        bad = client.tool("firn_do", {"action": "nope.missing"})
        check(bad.get("isError") is True and "nope.missing" in text_of(bad), "a bad action is a tool error with Firn's message")
        typed = client.tool("firn_do", {"action": "draw.rectangle", "args": {"x": "ten"}})
        check(typed.get("isError") is True and text_of(typed), "parameters that break the schema are refused")
        check(client.tool("firn_do", {"args": {}}).get("isError") is True, "firn_do without an action is refused")

        drawn = client.tool("firn_do", {"action": "app.batch", "args": {"name": "MCP shapes", "actions": [
            {"action": "draw.rectangle", "params": {"x": 20, "y": 20, "width": 80, "height": 50, "fill": "#ffcc00"}},
            {"action": "draw.ellipse", "params": {"x": 110, "y": 20, "width": 60, "height": 60, "fill": "#cc2244"}}]}})
        check(not drawn.get("isError") and json.loads(text_of(drawn))["count"] == 2, "app.batch draws through firn_do")
        state = json.loads(text_of(client.tool("firn_state")))
        check(state["image"]["last"] == "MCP shapes" and state["image"]["modified"], "the batch is one history entry")

        shot = client.tool("firn_screenshot")
        block = shot["content"][0]
        png = base64.b64decode(block["data"])
        width, height = int.from_bytes(png[16:20], "big"), int.from_bytes(png[20:24], "big")
        check(block["type"] == "image" and block["mimeType"] == "image/png" and png.startswith(b"\x89PNG\r\n\x1a\n")
              and width > 0 and height > 0 and len(png) > 1000,
              f"firn_screenshot returns a PNG ({width}x{height}, {len(png)} bytes)")

        firn_pids, xvfb_pids = client.pids()
        check(len(firn_pids) == 1 and all(alive(p) for p in firn_pids + xvfb_pids)
              and (len(xvfb_pids) == 1 or not env.get("FIRN_MCP_HEADLESS")),
              f"one Firn (pid {firn_pids}) and its Xvfb (pid {xvfb_pids}) are running")
        sessions = re.findall(r"on (\S+drive\.sock)", client.stderr())

        client.proc.stdin.close()   # end of input ends the session
        client.proc.wait(timeout=30)
        deadline = time.time() + 5
        while any(alive(p) for p in firn_pids + xvfb_pids) and time.time() < deadline:
            time.sleep(0.1)
        check(client.proc.returncode == 0 and not any(alive(p) for p in firn_pids + xvfb_pids),
              "closing stdin stops the server, Firn and Xvfb")
        check(sessions and not os.path.exists(os.path.dirname(sessions[0])), "the private session folder is removed")
        check("Firn pid" in client.stderr() and "stopped" in client.stderr(), "shutdown is logged on stderr")

        # SIGTERM takes the same path, with a document that has unsaved changes.
        client = Client(env)
        client.request("initialize", {"protocolVersion": "2024-11-05", "capabilities": {},
                                      "clientInfo": {"name": "mcp_tests", "version": "0"}})
        client.tool("firn_do", {"action": "file.new", "args": {"width": 64, "height": 64}})
        client.tool("firn_do", {"action": "draw.rectangle", "args": {"x": 4, "y": 4, "width": 20, "height": 20, "fill": "#000000"}})
        firn_pids, xvfb_pids = client.pids()
        client.proc.send_signal(signal.SIGTERM)
        client.proc.wait(timeout=30)
        deadline = time.time() + 5
        while any(alive(p) for p in firn_pids + xvfb_pids) and time.time() < deadline:
            time.sleep(0.1)
        check(firn_pids and not any(alive(p) for p in firn_pids + xvfb_pids),
              "SIGTERM stops Firn (with unsaved changes) and Xvfb too")
    finally:
        if client.proc.poll() is None:
            client.proc.kill()
            client.proc.wait()
        firn_pids, xvfb_pids = client.pids()
        for pid in firn_pids + xvfb_pids:   # only what this test started
            if alive(pid):
                os.kill(pid, signal.SIGKILL)
    print(f"{passed} MCP checks passed")


if __name__ == "__main__":
    main()
