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

    def __init__(self, env, args=()):
        self.errlog = tempfile.TemporaryFile(mode="w+")
        self.proc = subprocess.Popen([sys.executable, SERVER, *args], env=env, stdin=subprocess.PIPE,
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


FAKE_USER_CFG = """recent=/fake/recent.png
last_directory=/fake/folder
theme=FakeTheme
generate_server=Fake A|http://127.0.0.1:9/a
generate_server=Fake B|openrouter:vendor/model|with-bar
right_palette=Overview
generate_url=openrouter:vendor/model|with-bar
undo_memory_mb=77
"""


def fake_user_config(root):
    """A stand-in for the user's Firn settings; the real one is never read here."""
    folder = os.path.join(root, "firn")
    os.makedirs(folder)
    path = os.path.join(folder, "firn.cfg")
    with open(path, "w") as f:
        f.write(FAKE_USER_CFG)
    return path


def unit_checks():
    """Seeding the private configuration, without starting anything."""
    import firn_mcp
    with tempfile.TemporaryDirectory(prefix="firn-mcp-user-") as fake:
        path = fake_user_config(fake)
        before = (os.stat(path).st_mtime_ns, open(path, "rb").read())
        check(firn_mcp.user_config_file({"XDG_CONFIG_HOME": fake, "HOME": "/nowhere"}) == path,
              "the user's firn.cfg is found where Firn's Config::directory() keeps it")
        servers, url = firn_mcp.read_user_servers(path)
        check(servers == [("Fake A", "http://127.0.0.1:9/a"), ("Fake B", "openrouter:vendor/model|with-bar")]
              and url == "openrouter:vendor/model|with-bar",
              "the generate_server and generate_url lines are read, an address may hold a bar")
        text = firn_mcp.config_text(*firn_mcp.plan_servers((servers, url), []))
        check(all(line.startswith(("generate_server=", "generate_url=")) for line in text.splitlines())
              and len(text.splitlines()) == 3 and "Fake" in text and "/fake/" not in text and "77" not in text,
              "seeding copies only the image model server lines")
        check(firn_mcp.read_user_servers(os.path.join(fake, "missing.cfg")) == ([], ""),
              "a missing user configuration seeds nothing")

        added = [firn_mcp.parse_server("Added|http://127.0.0.1:9/added"), firn_mcp.parse_server("Fake A|http://new")]
        merged, active = firn_mcp.plan_servers((servers, url), added)
        check(merged[-2:] == added and len(merged) == 3 and active == "http://127.0.0.1:9/added",
              "--generate-server adds servers, replaces one of the same name, and the first given is active")
        check(firn_mcp.plan_servers((servers, url), added, "Fake B")[1] == "openrouter:vendor/model|with-bar",
              "--generate-url picks the active server by name")
        lone = firn_mcp.plan_servers(([], ""), [], "http://box.lan:1234")
        check(lone == ([("box.lan", "http://box.lan:1234")], "http://box.lan:1234"),
              "an address alone becomes a server named after its host")
        try:
            firn_mcp.parse_server("no-bar-here")
            refused = False
        except ValueError:
            refused = True
        check(refused, "a server without NAME|URL is refused")

        saved = dict(os.environ)
        try:
            os.environ.pop("FIRN_MCP_GENERATE_URL", None)
            os.environ.update(XDG_CONFIG_HOME=fake, FIRN_MCP_GENERATE_SERVERS="Env One|http://e1;Env Two|http://e2")
            opts = firn_mcp.parse_options(["--generate-server", "Flag|http://flag"])
            check([n for n, _ in opts.servers] == ["Fake A", "Fake B", "Flag", "Env One", "Env Two"]
                  and opts.active_server == "http://flag",
                  "flags come before FIRN_MCP_GENERATE_SERVERS, after the user's servers")
            opts = firn_mcp.parse_options(["--no-user-servers", "--generate-url", "Env Two"])
            check([n for n, _ in opts.servers] == ["Env One", "Env Two"] and opts.active_server == "http://e2",
                  "--no-user-servers skips the user's and --generate-url chooses")
            os.environ.pop("FIRN_MCP_GENERATE_SERVERS")
            opts = firn_mcp.parse_options(["--no-user-servers"])
            check(opts.servers == [] and "No image model server" in firn_mcp.instructions(opts.servers, opts.active_server),
                  "with no servers the instructions say generate.* will be refused")
        finally:
            os.environ.clear()
            os.environ.update(saved)
        note = firn_mcp.instructions(merged, active)
        check("Added (active)" in note and "Fake B" in note and "http" not in note and "generate.server" in note
              and "nothing to poll" in note, "the instructions name the servers, not their addresses, and say when generation is done")
        check((os.stat(path).st_mtime_ns, open(path, "rb").read()) == before, "the user's file is untouched")


def seeded_session(env):
    """A live Firn whose servers came from a (fake) user configuration plus a flag."""
    with tempfile.TemporaryDirectory(prefix="firn-mcp-user-") as fake:
        path = fake_user_config(fake)
        before = (os.stat(path).st_mtime_ns, open(path, "rb").read())
        client = Client(dict(env, XDG_CONFIG_HOME=fake), ["--generate-server", "Added|http://127.0.0.1:9/added"])
        try:
            init = client.request("initialize", {"protocolVersion": "2025-06-18", "capabilities": {},
                                                 "clientInfo": {"name": "mcp_tests", "version": "0"}})
            note = init["result"]["instructions"]
            check("Fake A" in note and "Added (active)" in note and "127.0.0.1" not in note,
                  "initialize names the configured servers to the agent")
            listed = json.loads(text_of(client.tool("do", {"action": "generate.server"})))
            names = [(s["name"], s["active"]) for s in listed["servers"]]
            check(names == [("Fake A", False), ("Fake B", False), ("Added", True)],
                  "Firn parses the private configuration: the user's servers and the added one, that one active")
            session = os.path.dirname(re.findall(r"on (\S+drive\.sock)", client.stderr())[0])
            with open(os.path.join(session, "config", "firn", "firn.cfg")) as f:
                private = f.read()
            check("/fake/" not in private and "FakeTheme" not in private and "undo_memory_mb=77" not in private,
                  "nothing else of the user's reaches the private configuration")
            switched = json.loads(text_of(client.tool("do", {"action": "generate.server", "args": {"name": "Fake A"}})))
            check([s["name"] for s in switched["servers"] if s["active"]] == ["Fake A"], "generate.server switches among them")
            firn_pids, xvfb_pids = client.pids()
            client.proc.stdin.close()
            client.proc.wait(timeout=30)
            deadline = time.time() + 5
            while any(alive(p) for p in firn_pids + xvfb_pids) and time.time() < deadline:
                time.sleep(0.1)
            check(not any(alive(p) for p in firn_pids + xvfb_pids), "and that session also leaves nothing running")
        finally:
            if client.proc.poll() is None:
                client.proc.kill()
                client.proc.wait()
            for pid in sum(client.pids(), []):
                if alive(pid):
                    os.kill(pid, signal.SIGKILL)
        check((os.stat(path).st_mtime_ns, open(path, "rb").read()) == before,
              "switching servers wrote only the private configuration, never the user's")


def main():
    unit_checks()
    firn = find_firn()
    if not firn or not os.path.isfile(firn):
        print(f"{passed} unit checks passed; skip the live ones: no firn program found (set FIRN_BIN or build it)")
        return
    env = dict(os.environ, FIRN_BIN=firn)
    for name in ("FIRN_DRIVE", "FIRN_MCP_GENERATE_SERVERS", "FIRN_MCP_GENERATE_URL"):
        env.pop(name, None)
    # The main sessions must not depend on the servers of whoever runs this.
    private = ["--no-user-servers"]
    if LINUX:
        if shutil.which("Xvfb"):
            env["FIRN_MCP_HEADLESS"] = "1"
        elif not os.environ.get("DISPLAY"):
            print(f"{passed} unit checks passed; skip the live ones: no display and no Xvfb")
            return
    print(f"testing {SERVER} against {firn}")

    client = Client(env, private)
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
        check(set(tools) == {"describe", "do", "state", "screenshot"}
              and all(t["inputSchema"]["type"] == "object" and t["description"] for t in tools.values())
              and tools["do"]["inputSchema"]["required"] == ["action"],
              "tools/list offers the four tools with schemas")
        check("`describe`" in tools["do"]["description"] and "app.batch" in tools["do"]["description"],
              "do points at describe and app.batch")
        check(client.request("tools/call", {"name": "firn_nope", "arguments": {}})["error"]["code"] == -32602,
              "an unknown tool is a protocol error")
        check(client.request("resources/list")["error"]["code"] == -32601, "an unknown method is reported")

        catalogue = json.loads(text_of(client.tool("describe")))
        names = {a["name"] for group in catalogue["actions"].values() for a in group}
        check({"file.new", "file.open", "file.save_as", "generate.image", "draw.rectangle", "app.batch"} <= names
              and "coordinate_system" in catalogue and "draw.rectangle" in catalogue["batch_safe"],
              "describe lists the catalogue grouped by prefix")
        check(all(a["name"].startswith(prefix + ".") for prefix, group in catalogue["actions"].items() for a in group),
              "each group holds its own prefix")
        one = json.loads(text_of(client.tool("describe", {"action": "draw.rectangle"})))
        check(one["name"] == "draw.rectangle" and "x" in one["input_schema"]["properties"],
              "describe with an action returns its input_schema")
        missing = client.tool("describe", {"action": "no.such_action"})
        check(missing.get("isError") is True, "describing an unknown action is a tool error")
        legacy = json.loads(text_of(client.tool("describe", {"legacy": True})))
        check(len(legacy["legacy_commands"]) > 50, "legacy commands are listed on request")
        filtered = json.loads(text_of(client.tool("describe", {"query": "ReSiZe"})))
        check([a["name"] for group in filtered["actions"].values() for a in group] == ["image.resize"],
              "a partial name narrows the catalogue")
        ui = json.loads(text_of(client.tool("do", {"action": "app.ui", "args": {"query": "new image"}})))
        check(any(c["label"] == "New image" and c["enabled"] for c in ui["controls"]),
              "app.ui reports the welcome controls")
        check(not client.tool("do", {"action": "app.click", "args": {"label": "New image"}}).get("isError")
              and json.loads(text_of(client.tool("state")))["popup"], "app.click opens the dialog")
        check(client.tool("do", {"action": "app.click", "args": {"label": "New image"}}).get("isError"),
              "app.click refuses controls behind a modal")
        check(not client.tool("do", {"action": "app.key", "args": {"key": "Escape"}}).get("isError")
              and not json.loads(text_of(client.tool("state")))["popup"], "app.key dismisses the dialog")

        made = client.tool("do", {"action": "file.new", "args": {"width": 200, "height": 100, "color": "#336699"}})
        check(not made.get("isError") and json.loads(text_of(made))["ok"] is True, "do file.new succeeds")
        state = json.loads(text_of(client.tool("state")))
        check(state["documents"] == 1 and state["image"]["width"] == 200 and state["image"]["height"] == 100,
              "state shows the new document")

        bad = client.tool("do", {"action": "nope.missing"})
        check(bad.get("isError") is True and "nope.missing" in text_of(bad), "a bad action is a tool error with Firn's message")
        typed = client.tool("do", {"action": "draw.rectangle", "args": {"x": "ten"}})
        check(typed.get("isError") is True and text_of(typed), "parameters that break the schema are refused")
        check(client.tool("do", {"args": {}}).get("isError") is True, "do without an action is refused")

        drawn = client.tool("do", {"action": "app.batch", "args": {"name": "MCP shapes", "actions": [
            {"action": "draw.rectangle", "params": {"x": 20, "y": 20, "width": 80, "height": 50, "fill": "#ffcc00"}},
            {"action": "draw.ellipse", "params": {"x": 110, "y": 20, "width": 60, "height": 60, "fill": "#cc2244"}}]}})
        check(not drawn.get("isError") and json.loads(text_of(drawn))["count"] == 2, "app.batch draws through do")
        state = json.loads(text_of(client.tool("state")))
        check(state["image"]["last"] == "MCP shapes" and state["image"]["modified"], "the batch is one history entry")

        shot = client.tool("screenshot")
        block = shot["content"][0]
        png = base64.b64decode(block["data"])
        width, height = int.from_bytes(png[16:20], "big"), int.from_bytes(png[20:24], "big")
        check(block["type"] == "image" and block["mimeType"] == "image/png" and png.startswith(b"\x89PNG\r\n\x1a\n")
              and width > 0 and height > 0 and len(png) > 1000,
              f"screenshot returns a PNG ({width}x{height}, {len(png)} bytes)")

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
        client = Client(env, private)
        client.request("initialize", {"protocolVersion": "2024-11-05", "capabilities": {},
                                      "clientInfo": {"name": "mcp_tests", "version": "0"}})
        client.tool("do", {"action": "file.new", "args": {"width": 64, "height": 64}})
        client.tool("do", {"action": "draw.rectangle", "args": {"x": 4, "y": 4, "width": 20, "height": 20, "fill": "#000000"}})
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
    seeded_session(env)
    print(f"{passed} MCP checks passed")


if __name__ == "__main__":
    main()
