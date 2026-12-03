# Driving Firn from outside

Everything the menus and tool options do is also an **action**: a name, a set
of parameters, and the same App function the menu item calls. Actions are
registered in `app/src/Actions.cpp`, so the two cannot drift apart, and the
program can be asked what it offers rather than being told out of band.

Three ways in, one surface:

- **`firn-cli`**, the command line client (`tools/cli.cpp`).
- **The driver socket** directly: `$FIRN_DRIVE` (default `/tmp/firn-drive.sock`),
  one command per line, one reply per command, sent once the frames for that
  command have run. `scripts/drive.py` is the Python client. On Windows
  (default `%TEMP%\firn-drive.sock`) the path is an address file holding
  `firn-drive <port> <token>`: connect to that loopback port and send the
  token as the first line, then speak the same protocol. A connection that
  does not is dropped (`app/src/DriveAddress.h`).
- **`.PspScript` files**, through `scripts/firn-script.py`, which also reach
  the original's own commands (`docs/COMMANDS.md`).

## The command line

```sh
firn-cli --launch                       # start the program and wait for it
firn-cli describe                       # every action and its parameters, as JSON
firn-cli do file.new '{"width":800,"height":600,"color":"#204080"}'
firn-cli do layer.new
firn-cli do select.ellipse '{"x0":80,"y0":60,"x1":320,"y1":240,"feather":6}'
firn-cli do edit.content_aware_fill
firn-cli state                          # what is open, as JSON
firn-cli shot preview.png               # what the window is showing
firn-cli do file.save_as '{"path":"out.ora"}'
firn-cli quit
```

`--socket PATH` picks a different socket, so several instances can be driven
at once. `raw` sends the driver's own wire steps for replaying input
(`raw 'click 100 200'`, `raw 'key z ctrl'`), which is how the UI itself is
tested.

## The manual

`docs/API-reference.md` is every action with its parameters, and
`docs/api.json` is the same thing as JSON Schema, one schema per action,
which is the shape a tool-calling client already reads. Both are generated
from the running program by `scripts/gen_api_docs.py`, and CI fails if what
is committed no longer matches what the program reports, so neither can
fall behind the code.

```sh
python3 scripts/gen_api_docs.py          # rewrite both after changing an action
python3 scripts/gen_api_docs.py --check  # what CI runs
```

## Discovery

`describe` returns the action list with a summary and typed parameters for
each, the tool names `tool.select` accepts, and a note that the original's
`App.Do` commands are accepted under their own names too. A client needs
nothing else to work out what it can do:

```json
{"firn":"action api","version":1,
 "actions":[{"name":"image.resize","summary":"Resize the image",
             "params":[{"name":"width","type":"number","summary":"pixels"},
                       {"name":"height","type":"number","summary":"pixels"},
                       {"name":"filter","type":"string","summary":"smart, lanczos, ..."}]}],
 "tools":["Pan","Zoom","Selection","Paint Brush", "..."]}
```

## Replies

Every action replies with JSON. Success is `{"ok":true}` plus whatever the
action returns; a failure comes back as a message on stderr and a non-zero
exit from `firn-cli`, and as `error <message>` on the socket. `state`
reports the tool, the open documents, and for the current image its size,
zoom, history position, selection and full layer list.

## Adding an action

Register it in `app/src/Actions.cpp` next to its neighbours, calling the same
`App` method the menu item calls. Give it a dotted name, a one-line summary
and a parameter for anything the dialog asks for. It then appears in
`describe`, works from `firn-cli`, from the socket and from a script, with no
further wiring.

## Drawing without mouse gestures

All geometry uses image pixels, with (0, 0) at the top left. `draw.rectangle`
and `draw.ellipse` take `x`, `y`, `width`, and `height`. `draw.polygon` takes
`points: [[x,y], ...]`. `draw.path` takes Bezier nodes with `x`, `y`, and
optional absolute `in`/`out` control points. Shapes accept `fill`, `stroke`,
`stroke_width`, `antialias`, and an undo/object `name`. Colors are `#RRGGBB`
or `#RRGGBBAA`; shape paints also accept `none`.

The default `target: "raster"` paints the active raster layer through the
current selection. Like the brush tools, raster drawing reduces a deep
layer to 8 bits, undoably. `target: "vector"` adds an editable object to an
active vector layer; create one with `layer.new_vector`. Vector drawing
rejects an active raster selection rather than silently ignoring it.
Open paths require `fill: "none"` and a stroke. `draw.stroke` paints ordered
points with `color`, `size`, `hardness` and per-stroke `opacity` (0 to 1).
`edit.fill` replaces pixels through the selection without changing materials.
API drawing rejects mask/selection edit mode; exit that mode first.

## One transaction, one undo

`app.batch` takes a `name` and 1–256 `actions`, each containing `action` and
optional `params`. The request is prevalidated, executed in order, and
recorded as one undo entry. A failure restores the document and its original
undo/redo history; the error identifies the zero-based child index.
Successful replies include `count` and ordered `results`.

Only actions advertised with `batch_safe: true` are accepted. Currently
these are the drawing and fill actions, raster/vector layer creation,
layer properties/selection, and the basic selection actions. File writes,
clipboard access, tool settings, history actions, legacy commands and nested
batches are rejected before any edits happen. Batches require an existing
image. Intermediate states are never rendered; file saves belong after the
successful batch. Undo memory accounts for the boundary document snapshots.

A complete editable kitten is included as `samples/api-cat.json`:

```sh
build/tools/firn-cli --launch do file.new '{"width":500,"height":460,"color":"#FFF4E9"}'
build/tools/firn-cli do app.batch --file samples/api-cat.json
build/tools/firn-cli do file.save_as '{"path":"kitten.ora"}'
build/tools/firn-cli do file.save_as '{"path":"kitten.png"}'
```

`--file` accepts formatted JSON and sends one compact protocol line. Direct
JSON arguments work as before. `firn-cli describe draw.path` (or
`app.describe` with `name`) returns just that action. Discovery version 2
includes nested schemas, correctly typed literal defaults, examples, and
transaction eligibility. Computed defaults use `x-default-description`.
Modern action calls enforce required fields, types, enums and advertised
constraints; unknown fields are errors. This intentionally rejects inputs
such as numeric strings that were previously coerced. Legacy commands keep
their original permissive parsing, are explicitly marked as unschematized,
and common drawing-workflow replacements appear in `legacy_replacements`.

## MCP server

`scripts/firn_mcp.py` is a [Model Context Protocol](https://modelcontextprotocol.io)
server over stdio, written against the Python standard library alone (3.10
or later). It puts the action API behind four tools, so any MCP client can
operate Firn without being taught anything about it. The names are bare
because every client already namespaces a server's tools by the server's
name: `firn_do` in egirl, `mcp__firn__do` in Claude Code, `firn.do` in Codex.

| Tool | What it does |
|---|---|
| `describe` | No arguments: every action's name and summary, grouped by prefix, plus the coordinate system, the `batch_safe` actions and the tool names. `{"action": "draw.path"}`: that action's full `input_schema`, defaults and examples. `{"legacy": true}` also lists the original's unschematized commands. |
| `do` | `{"action": NAME, "args": {...}}` runs one action and returns its JSON reply. A refusal comes back as a tool error (`isError`) carrying Firn's message, so the model can correct itself. `app.batch` makes several edits one atomic undo step. |
| `state` | What `firn-cli state` prints: documents, size, zoom, selection, history and the layer list. |
| `screenshot` | The window as it is drawn now, returned as MCP image content (`image/png`), for a model that can look at what it did. |

Opening and saving are the `file.open` and `file.save_as` actions; there are
no separate tools for them.

**Lifecycle.** Nothing starts until the first tool call. Then the server
starts its own Firn on a driver socket inside a fresh temporary folder, with
`XDG_CONFIG_HOME` pointed into that folder too, so it never reaches an editor
the user already has open and never sees or rewrites their settings,
layout or recent files (apart from the image model servers, below). With no `DISPLAY`, or with `--headless` /
`FIRN_MCP_HEADLESS=1`, it runs Firn under a private Xvfb on whichever display
number is free (`Xvfb -displayfd`). When its input ends, or on SIGTERM,
SIGINT or SIGHUP, it sends Firn `quit` (which exits without the
unsaved-changes prompt, so save first), then stops Firn and Xvfb **by PID**
if either lingers, and removes the folder. On Linux both children also carry
a parent-death signal, so even a server that is killed outright leaves
nothing behind. If Firn itself dies mid-session, the next call says so and
the one after starts a fresh instance. Screenshots go through the driver's
`app.screenshot` into that private folder and are deleted once read.
Everything it logs goes to stderr; stdout is the protocol.

| Option | Meaning |
|---|---|
| `--headless`, `FIRN_MCP_HEADLESS=1` | always use a private Xvfb, even with a display |
| `--display :N` | run Firn on that existing X display instead |
| `--socket PATH` | attach to the Firn already listening there (left running at the end); if none is, start one there |
| `--firn PATH`, `FIRN_BIN` | the `firn` program; otherwise `PATH`, then `build/app/firn` |
| `FIRN_WINDOW` | window size, default `1280x800`, which is also the screenshot size |
| `FIRN_MCP_TIMEOUT` | seconds one call may take, default 600 (generation is slow) |
| `--generate-server "NAME\|URL"` (repeatable), `FIRN_MCP_GENERATE_SERVERS="NAME\|URL;NAME\|URL"` | image model servers to offer; the first one given becomes the active one |
| `--generate-url NAME_OR_URL`, `FIRN_MCP_GENERATE_URL` | which server is active, by name or address |
| `--no-user-servers` | do not carry over the user's own image model servers |

It talks to the driver socket itself, so it needs `firn` but not `firn-cli`.

**Image model servers.** A private configuration starts empty, and an agent
cannot add a server (`generate.server` only switches among configured ones),
so without help every `generate.*` action would be refused. The server
therefore seeds the private `firn.cfg` from the user's own: it reads that file
(found the way `Config::directory()` finds it, `$XDG_CONFIG_HOME/firn/firn.cfg`
or `~/.config/firn/firn.cfg`) and copies **only** its `generate_server=` and
`generate_url=` lines -- no recent files, folders, palettes or theme -- and
never writes to it. Servers from the options above are added after the
user's, replacing one of the same name. The startup instructions tell the
agent the servers' names (not their addresses, which can carry a key) and
that `generate.server` switches between them. A `generate.*` or
`image.upscale` call returns only once the model's answer is in the document,
so its `{"ok":true}` is the signal that it finished and there is nothing to
poll; `state` then shows it as `image.last` and in the layer list. A refusal
ending "is still running" means a job started from the window is still at
work.

```sh
python3 scripts/firn_mcp.py --no-user-servers --generate-server "sdcpp|http://gpu-box:1234"
```

**Claude Code:**

```sh
claude mcp add firn -- python3 /path/to/Firn/scripts/firn_mcp.py
claude mcp add firn -e FIRN_MCP_HEADLESS=1 -- python3 /path/to/Firn/scripts/firn_mcp.py  # keep it off screen
```

**egirl** (`[[mcp.servers]]`, stdio form). egirl prefixes each tool with the
server's name, so these arrive as `firn_describe`, `firn_do`, `firn_state` and
`firn_screenshot`:

```toml
[[mcp.servers]]
name = "firn"
command = "python3"
args = ["/path/to/Firn/scripts/firn_mcp.py", "--headless"]
```

**Codex** (`~/.codex/config.toml`); raise the tool timeout if it will run
`generate.*` actions, which wait for the image model:

```toml
[mcp_servers.firn]
command = "python3"
args = ["/path/to/Firn/scripts/firn_mcp.py"]
env = { FIRN_MCP_HEADLESS = "1" }
tool_timeout_sec = 600
```

`scripts/mcp_tests.py` runs the server as a client would: the handshake,
the tool list, the catalogue, actions and their errors, a batch, a
screenshot, and that closing stdin or sending SIGTERM leaves no Firn or
Xvfb process behind, checked by PID. The main sessions run with
`--no-user-servers`; the seeding is checked against a stand-in user
configuration in a temporary folder, never the real one. It uses `FIRN_BIN`, then
`build/app/firn`, then `PATH`, and skips when there is no Firn.

```sh
python3 scripts/mcp_tests.py [build-dir]
```

## Isolated instances

Use `--socket PATH` to connect to a particular instance. `--launch` reuses
an existing listener at that address, and can locate the sibling app binary
on Linux, macOS and Windows. Starting a second app at an occupied address fails
without unlinking the original listener. `scripts/drive.py --kill` shuts down
only its selected socket; it no longer kills other Firn processes. The test
and documentation scripts use private sockets and configuration directories.

On macOS, a normal build also creates `build/app/Firn.app`, which Finder and
computer-use clients can discover directly. This is a development bundle;
SDL2 still needs to be installed as described in `BUILDING.md`.

The typed action schemas do not yet cover all inherited effect commands.
Their names remain discoverable for compatibility; do not infer schemas for
those commands from the typed replacements. Full ImGui control accessibility
is also separate work from the macOS pointer and keyboard fixes.
