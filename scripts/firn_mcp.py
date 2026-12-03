#!/usr/bin/env python3
"""An MCP server for Firn: lets any Model Context Protocol client operate the
editor through its action API (docs/API.md).

    python3 scripts/firn_mcp.py [--headless] [--display :N] [--socket PATH] [--firn PATH]

Speaks JSON-RPC 2.0 over stdio (one message per line) and offers four tools:

    firn_describe(action?, legacy?)   the action catalogue, or one action's full schema
    firn_do(action, args?)            run one action; Firn's JSON reply, or an error
    firn_state()                      what is open, as JSON
    firn_screenshot()                 the window as a PNG image

Firn is started lazily, on the first tool call, on a private driver socket in
a temporary folder and with a private configuration folder, so it never
touches an editor the user already has open, nor their settings. When there
is no display (or with --headless / FIRN_MCP_HEADLESS=1) it runs under its
own Xvfb on a free display number. On end of input, SIGTERM, SIGINT or
SIGHUP it asks Firn to quit, then stops it and Xvfb by PID if they linger.

    --socket PATH   attach to the Firn already listening there instead (it is
                    left running on exit); if nothing listens, start one there
    --display :N    run Firn on this existing X display rather than Xvfb
    --headless      always use a private Xvfb, even when DISPLAY is set
    --firn PATH     the firn binary (also FIRN_BIN; default: PATH, then build/)

Environment: FIRN_BIN, FIRN_MCP_HEADLESS=1, FIRN_WINDOW (default 1280x800),
FIRN_MCP_TIMEOUT (seconds one call may take, default 600).

Everything written to stdout is protocol; diagnostics go to stderr. The
server talks to Firn's driver socket itself (drive.open_socket), so it needs
neither firn-cli nor anything beyond python3.
"""
import argparse, base64, json, os, queue, shutil, signal, subprocess, sys, tempfile, threading, time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import drive  # noqa: E402

SERVER_VERSION = "1.0.0"
# Newest first. A client asking for one of these gets it back; anything else
# gets the newest, and the client decides whether it can live with that.
PROTOCOL_VERSIONS = ["2025-06-18", "2025-03-26", "2024-11-05"]
LINUX = sys.platform.startswith("linux")


def log(*parts):
    print("firn_mcp:", *parts, file=sys.stderr, flush=True)


class FirnError(Exception):
    """Something Firn (or starting it) refused; reported as a tool error."""


TOOLS = [
    {
        "name": "firn_describe",
        "description": (
            "List what Firn, a raster image editor, can do. With no arguments: every action's name and "
            "one-line summary, grouped by prefix (file, edit, image, layer, select, draw, generate, ...), "
            "plus the coordinate system and the actions allowed inside app.batch. With `action`: that "
            "action's full JSON Schema (input_schema), defaults and examples. Call this before firn_do, "
            "and fetch an action's schema before calling it: unknown or mistyped fields are rejected."),
        "inputSchema": {
            "type": "object",
            "properties": {
                "action": {"type": "string", "description": "A dotted action name, e.g. draw.rectangle. Omit for the catalogue."},
                "legacy": {"type": "boolean", "description": "Also list the original program's unschematized "
                           "command names, which firn_do accepts too. Prefer the typed actions.", "default": False},
            },
            "additionalProperties": False,
        },
        "annotations": {"title": "Describe Firn actions", "readOnlyHint": True, "openWorldHint": False},
    },
    {
        "name": "firn_do",
        "description": (
            "Run one Firn action and return its JSON reply. Call firn_describe first to find the action "
            "and its parameters; `args` must match its input_schema exactly. Coordinates are image pixels, "
            "origin top left. Most edits need an open image (file.new or file.open). For several edits that "
            "should succeed or fail together and undo as one step, use app.batch with "
            "{\"name\": ..., \"actions\": [{\"action\": ..., \"params\": {...}}, ...]} (only batch_safe "
            "actions). Save with file.save_as {\"path\": ...}; .ora keeps everything, .png flattens. "
            "A refused action comes back as an error with Firn's message."),
        "inputSchema": {
            "type": "object",
            "properties": {
                "action": {"type": "string", "description": "A dotted action name from firn_describe, e.g. file.new."},
                "args": {"type": "object", "description": "The action's parameters, per its input_schema. Omit or {} for none."},
            },
            "required": ["action"],
            "additionalProperties": False,
        },
        "annotations": {"title": "Run a Firn action", "destructiveHint": True, "openWorldHint": False},
    },
    {
        "name": "firn_state",
        "description": (
            "Firn's current state as JSON: the active tool, how many documents are open, and for the current "
            "image its size, zoom, selection, undo history position, active layer and the full layer list "
            "(index 0 is the bottom)."),
        "inputSchema": {"type": "object", "properties": {}, "additionalProperties": False},
        "annotations": {"title": "Firn state", "readOnlyHint": True, "openWorldHint": False},
    },
    {
        "name": "firn_screenshot",
        "description": (
            "A PNG screenshot of the Firn window as it is drawn now: the canvas with the image, plus the "
            "editor's palettes and menus around it. Use it to look at the result of an edit."),
        "inputSchema": {"type": "object", "properties": {}, "additionalProperties": False},
        "annotations": {"title": "Screenshot Firn", "readOnlyHint": True, "openWorldHint": False},
    },
]
TOOL_NAMES = {t["name"] for t in TOOLS}

INSTRUCTIONS = (
    "Firn is a layered raster image editor. Start with firn_describe to see its actions, then firn_do to "
    "run them (file.new makes an image). firn_state reports the layers; firn_screenshot shows the window. "
    "The editor runs privately for this session and closes when the session ends, so save work with "
    "file.save_as before finishing.")


def find_firn(explicit):
    """The firn binary: --firn, FIRN_BIN, PATH, then a build beside this script."""
    for candidate in (explicit, os.environ.get("FIRN_BIN")):
        if candidate:
            return candidate
    on_path = shutil.which("firn")
    if on_path:
        return on_path
    for build in ("build", "build-release", "build-debug"):
        path = drive.binary(os.path.join(drive.ROOT, build), "app", "firn")
        if os.path.isfile(path):
            return path
    return None


def die_with_parent():
    """Linux: have the kernel kill the child if this server dies without
    cleaning up (SIGKILL, a crash), so nothing is orphaned."""
    if not LINUX:
        return None
    try:
        import ctypes
        libc = ctypes.CDLL(None, use_errno=True)
    except OSError:
        return None

    def set_pdeathsig():
        libc.prctl(1, signal.SIGKILL)   # PR_SET_PDEATHSIG
    return set_pdeathsig


def stop_process(proc, name, grace):
    """Waits for proc to exit, then terminates and kills it, by PID only."""
    if proc is None or proc.poll() is not None:
        return
    try:
        proc.wait(timeout=grace)
        return
    except subprocess.TimeoutExpired:
        pass
    log(f"{name} (pid {proc.pid}) did not exit; stopping it")
    for stop in (proc.terminate, proc.kill):
        try:
            stop()
            proc.wait(timeout=3)
            return
        except subprocess.TimeoutExpired:
            continue
        except OSError:
            return


class Firn:
    """One editor instance, started on first use."""

    def __init__(self, opts):
        self.opts = opts
        self.lock = threading.Lock()
        self.session = None   # private temp folder: socket, config, log, screenshots
        self.sock_path = opts.socket
        self.owned = False    # started by us, so ours to stop
        self.proc = None
        self.xvfb = None
        self.conn = None
        self.buf = b""
        self.shots = 0
        self.timeout = float(os.environ.get("FIRN_MCP_TIMEOUT", "600"))

    # -- lifecycle ---------------------------------------------------------

    def ensure(self):
        if self.proc is not None and self.proc.poll() is not None:
            code = self.proc.returncode
            self._reset()
            raise FirnError(f"Firn exited (status {code}); its open documents are gone. "
                            "The next call starts a fresh instance.")
        if self.conn is not None:
            return
        if self.session is None:
            self.session = tempfile.mkdtemp(prefix="firn-mcp-")
            if not self.sock_path:
                self.sock_path = os.path.join(self.session, "drive.sock")
        if self.opts.socket and self._try_connect():
            log(f"attached to the Firn already on {self.sock_path}")
            return
        self._launch()

    def _try_connect(self):
        try:
            self.conn = drive.open_socket(self.sock_path, timeout=self.timeout)
            self.buf = b""
            return True
        except OSError:
            self.conn = None
            return False

    def _start_xvfb(self):
        xvfb = shutil.which("Xvfb")
        if not xvfb:
            raise FirnError("no display and no Xvfb to make one: install Xvfb (xvfb package) "
                            "or run with DISPLAY set")
        read_fd, write_fd = os.pipe()
        try:
            self.xvfb = subprocess.Popen(
                [xvfb, "-displayfd", str(write_fd), "-screen", "0", "1920x1200x24", "-nolisten", "tcp"],
                pass_fds=(write_fd,), stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL,
                stderr=subprocess.DEVNULL, start_new_session=True, preexec_fn=die_with_parent())
        finally:
            os.close(write_fd)
        number = b""
        with os.fdopen(read_fd, "rb") as pipe:
            # Xvfb writes the display number once it accepts connections.
            number = pipe.readline().strip()
        if not number.isdigit():
            stop_process(self.xvfb, "Xvfb", 0)
            self.xvfb = None
            raise FirnError("Xvfb did not start")
        log(f"started Xvfb pid {self.xvfb.pid} on display :{number.decode()}")
        return ":" + number.decode()

    def _launch(self):
        binary = find_firn(self.opts.firn)
        if not binary:
            raise FirnError("cannot find the firn program: put it on PATH, or set FIRN_BIN")
        env = dict(os.environ, FIRN_DRIVE=self.sock_path, XDG_CONFIG_HOME=os.path.join(self.session, "config"))
        env.setdefault("FIRN_WINDOW", "1280x800")
        env.pop("FIRN_APP", None)
        os.makedirs(env["XDG_CONFIG_HOME"], exist_ok=True)
        if self.opts.display:
            env["DISPLAY"] = self.opts.display
        elif LINUX and (self.opts.headless or not os.environ.get("DISPLAY")):
            env["DISPLAY"] = self._start_xvfb()
            env.pop("WAYLAND_DISPLAY", None)
        log_path = os.path.join(self.session, "firn.log")
        with open(log_path, "w") as out:
            self.proc = subprocess.Popen([binary], env=env, stdin=subprocess.DEVNULL, stdout=out,
                                         stderr=subprocess.STDOUT, start_new_session=True,
                                         preexec_fn=die_with_parent())
        self.owned = True
        log(f"started Firn pid {self.proc.pid} ({binary}) on {self.sock_path} display {env.get('DISPLAY', '-')}")
        deadline = time.time() + 30
        while not self._try_connect():
            if self.proc.poll() is not None or time.time() > deadline:
                tail = ""
                try:
                    with open(log_path) as f:
                        tail = f.read()[-1500:].strip()
                except OSError:
                    pass
                self.stop()
                raise FirnError("Firn did not start" + (f": {tail}" if tail else ""))
            time.sleep(0.1)
        self._exchange("wait 2")   # let the first frames run so the window is drawn

    def _reset(self):
        if self.conn is not None:
            try:
                self.conn.close()
            except OSError:
                pass
        self.conn = None
        self.proc = None
        stop_process(self.xvfb, "Xvfb", 0)
        self.xvfb = None
        self.owned = False

    def stop(self, graceful=True):
        """Quit Firn if we started it, then Xvfb; never touches other processes.
        graceful=False skips asking over the socket (a call still holds it)."""
        if self.owned and self.proc is not None and self.proc.poll() is None:
            try:
                if not graceful:
                    raise FirnError("busy")
                if self.conn is None:
                    self._try_connect()
                if self.conn is not None:
                    self.conn.settimeout(5)
                    self._exchange("quit")
            except (OSError, FirnError):
                pass
            stop_process(self.proc, "Firn", 10 if graceful else 0)
            log(f"Firn pid {self.proc.pid} stopped")
        if self.conn is not None:
            try:
                self.conn.close()
            except OSError:
                pass
            self.conn = None
        if self.xvfb is not None:
            pid = self.xvfb.pid
            if self.xvfb.poll() is None:
                self.xvfb.terminate()
            stop_process(self.xvfb, "Xvfb", 5)
            log(f"Xvfb pid {pid} stopped")
            self.xvfb = None
        self.proc = None
        self.owned = False
        if self.session:
            shutil.rmtree(self.session, ignore_errors=True)
            self.session = None

    # -- protocol ----------------------------------------------------------

    def _exchange(self, line):
        """Sends one driver line and returns the payload after "ok "."""
        try:
            self.conn.sendall(line.encode("utf-8") + b"\n")
            while b"\n" not in self.buf:
                chunk = self.conn.recv(65536)
                if not chunk:
                    raise OSError("connection closed")
                self.buf += chunk
        except OSError as e:
            if self.conn is not None:
                self.conn.close()
            self.conn = None
            raise FirnError(f"lost the connection to Firn ({e})") from None
        reply, self.buf = self.buf.split(b"\n", 1)
        text = reply.decode("utf-8", "replace")
        return text[3:] if text.startswith("ok ") else text

    def call(self, line):
        with self.lock:
            self.ensure()
            return self._exchange(line)

    def action(self, name, args):
        """Runs an action; returns the parsed JSON reply or raises FirnError."""
        if not name or any(c.isspace() for c in name):
            raise FirnError(f"not an action name: {name!r}")
        payload = self.call(f"do {name} " + json.dumps(args, separators=(",", ":"), ensure_ascii=False))
        if payload.startswith("error ") or payload == "error":
            raise FirnError(payload[6:] or "failed")
        if payload.startswith("result error"):
            raise FirnError(payload[13:] or "failed")
        if payload.startswith("result "):
            payload = payload[7:]
        try:
            return json.loads(payload)
        except ValueError:
            return payload   # a driver reply that is not JSON (app.screenshot's state line)

    def screenshot(self):
        with self.lock:
            self.ensure()
            self.shots += 1
            path = os.path.join(self.session, f"shot-{self.shots}.png")
            try:
                payload = self._exchange("do app.screenshot " + json.dumps({"path": path}))
                if payload.startswith("error"):
                    raise FirnError(payload[6:] or "screenshot failed")
                with open(path, "rb") as f:
                    data = f.read()
            except OSError as e:
                raise FirnError(f"screenshot failed: {e}") from None
            finally:
                try:
                    os.remove(path)
                except OSError:
                    pass
        if not data.startswith(b"\x89PNG"):
            raise FirnError("screenshot was not a PNG")
        return data


def describe(firn, action=None, legacy=False):
    if action:
        reply = firn.action("app.describe", {"name": action})
        found = reply.get("actions") or [] if isinstance(reply, dict) else []
        if not found:
            raise FirnError(f"no action named {action}")
        return found[0]
    full = firn.action("app.describe", {})
    groups = {}
    for a in full.get("actions", []):
        groups.setdefault(a["name"].split(".")[0], []).append({"name": a["name"], "summary": a.get("summary", "")})
    out = {
        "firn": full.get("firn"),
        "version": full.get("version"),
        "coordinate_system": full.get("coordinate_system"),
        "actions": groups,
        "batch_safe": [a["name"] for a in full.get("actions", []) if a.get("batch_safe")],
        "tools": full.get("tools", []),
        "next": "firn_describe {\"action\": NAME} gives that action's input_schema; run it with firn_do.",
    }
    if legacy:
        out["legacy_commands"] = full.get("commands", [])
        out["legacy_note"] = full.get("commands_note")
        out["legacy_replacements"] = full.get("legacy_replacements")
    else:
        out["legacy"] = (f"{len(full.get('commands', []))} commands of the original program are accepted too, "
                         "without schemas; firn_describe {\"legacy\": true} lists them.")
    return out


def text_result(value, error=False):
    text = value if isinstance(value, str) else json.dumps(value, ensure_ascii=False)
    result = {"content": [{"type": "text", "text": text}]}
    if error:
        result["isError"] = True
    return result


def call_tool(firn, name, args):
    if not isinstance(args, dict):
        return text_result("arguments must be an object", error=True)
    try:
        if name == "firn_describe":
            action = args.get("action")
            if action is not None and not isinstance(action, str):
                return text_result("action must be a string", error=True)
            return text_result(describe(firn, action, bool(args.get("legacy"))))
        if name == "firn_do":
            action, params = args.get("action"), args.get("args", {})
            if not isinstance(action, str) or not action:
                return text_result("firn_do needs an action name (see firn_describe)", error=True)
            if params is None:
                params = {}
            if not isinstance(params, dict):
                return text_result("args must be a JSON object", error=True)
            return text_result(firn.action(action, params))
        if name == "firn_state":
            payload = firn.call("state_json")
            try:
                return text_result(json.loads(payload))
            except ValueError:
                return text_result(payload, error=payload.startswith("error"))
        if name == "firn_screenshot":
            png = firn.screenshot()
            return {"content": [{"type": "image", "mimeType": "image/png",
                                 "data": base64.b64encode(png).decode("ascii")}]}
    except FirnError as e:
        return text_result(str(e), error=True)
    return text_result(f"unknown tool {name}", error=True)


class Server:
    def __init__(self, firn):
        self.firn = firn
        self.out_lock = threading.Lock()
        # Tool calls run in order on one long-lived thread, off the reader, so
        # ping and cancellation notices still get through during a long call.
        # One thread rather than one per call because it is what launches Firn
        # and Xvfb, and the kernel's parent-death signal follows the thread
        # that forked them: a short-lived thread would take them down with it.
        self.calls = queue.Queue()
        self.worker = threading.Thread(target=self._work, daemon=True)
        self.worker.start()

    def send(self, message):
        data = json.dumps(message, separators=(",", ":"), ensure_ascii=False) + "\n"
        with self.out_lock:
            sys.stdout.write(data)
            sys.stdout.flush()

    def reply(self, rid, result=None, error=None):
        msg = {"jsonrpc": "2.0", "id": rid}
        if error is not None:
            msg["error"] = error
        else:
            msg["result"] = result
        self.send(msg)

    def handle(self, msg):
        if not isinstance(msg, dict) or msg.get("jsonrpc") != "2.0":
            self.reply(msg.get("id") if isinstance(msg, dict) else None,
                       error={"code": -32600, "message": "invalid request"})
            return
        method, rid, params = msg.get("method"), msg.get("id"), msg.get("params") or {}
        if method is None:
            return   # a response to something we never ask; ignore
        if "id" not in msg:
            return   # notifications: initialized, cancelled, ... need no answer
        if method == "initialize":
            asked = params.get("protocolVersion")
            version = asked if asked in PROTOCOL_VERSIONS else PROTOCOL_VERSIONS[0]
            self.reply(rid, {
                "protocolVersion": version,
                "capabilities": {"tools": {"listChanged": False}},
                "serverInfo": {"name": "firn", "title": "Firn image editor", "version": SERVER_VERSION},
                "instructions": INSTRUCTIONS,
            })
        elif method == "ping":
            self.reply(rid, {})
        elif method == "tools/list":
            self.reply(rid, {"tools": TOOLS})
        elif method == "tools/call":
            name = params.get("name")
            if name not in TOOL_NAMES:
                self.reply(rid, error={"code": -32602, "message": f"unknown tool: {name}"})
                return
            self.calls.put((rid, name, params.get("arguments") or {}))
        else:
            self.reply(rid, error={"code": -32601, "message": f"method not found: {method}"})

    def _work(self):
        while True:
            item = self.calls.get()
            if item is None:
                return
            self._call(*item)

    def _call(self, rid, name, args):
        try:
            result = call_tool(self.firn, name, args)
        except Exception as e:   # never leave a request unanswered
            log(f"{name} failed: {e!r}")
            result = text_result(f"internal error: {e}", error=True)
        self.reply(rid, result)

    def run(self):
        stdin = sys.stdin.buffer
        while True:
            line = stdin.readline()
            if not line:
                break
            line = line.strip()
            if not line:
                continue
            try:
                msg = json.loads(line)
            except ValueError as e:
                self.reply(None, error={"code": -32700, "message": f"parse error: {e}"})
                continue
            for one in msg if isinstance(msg, list) else [msg]:
                self.handle(one)
        # End of input: let calls already asked for answer (briefly), then stop.
        self.calls.put(None)
        self.worker.join(timeout=10)


def main():
    p = argparse.ArgumentParser(description="MCP server for the Firn image editor (stdio).")
    p.add_argument("--headless", action="store_true", help="run Firn under a private Xvfb")
    p.add_argument("--display", help="run Firn on this X display instead of Xvfb")
    p.add_argument("--socket", help="driver socket to attach to (or to start Firn on)")
    p.add_argument("--firn", help="the firn binary")
    opts = p.parse_args()
    opts.headless = opts.headless or os.environ.get("FIRN_MCP_HEADLESS") == "1"

    firn = Firn(opts)

    def on_signal(signum, _frame):
        raise SystemExit(128 + signum)
    for sig in ("SIGTERM", "SIGINT", "SIGHUP"):
        if hasattr(signal, sig):
            signal.signal(getattr(signal, sig), on_signal)

    try:
        Server(firn).run()
    except SystemExit:
        pass
    finally:
        # A worker may still hold the lock mid-call; take it if it frees up
        # soon, and stop by PID regardless.
        got = firn.lock.acquire(timeout=5)
        try:
            firn.stop(graceful=got)
        finally:
            if got:
                firn.lock.release()


if __name__ == "__main__":
    main()
