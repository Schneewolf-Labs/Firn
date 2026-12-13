# Driving Firn from outside

Firn publishes typed actions for editing images and controlling the window.
Start with `firn-cli list` or the MCP `describe` tool. Prefer a direct action
for repeatable edits. To operate a dialog, inspect its visible controls
with `app.ui` and use `app.click`, `app.key` and `app.type`.

- **MCP** through [the Python server](#mcp-server).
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

Run `firn-cli --help` for the command list. From a source build the executable
is `build/tools/firn-cli`. On Linux without a display, run the whole shell
session under Xvfb so the display stays alive between calls.

```sh
firn-cli --launch                      # start or connect and print state
firn-cli list layer                    # search names and summaries
firn-cli describe draw.rectangle       # inspect one schema
firn-cli do file.new width=800 height=600 color='#204080'
firn-cli do layer.new
firn-cli do draw.rectangle x=40 y=60 width=300 height=180 fill='#ffbb33'
firn-cli shot preview.png              # capture the window
firn-cli do file.save_as path=out.ora  # save the document
firn-cli do file.save_copy path=out.png # export a preview and keep out.ora active
firn-cli state
```

`--launch photo.jpg` opens the image in a new tab, including when a listener
already exists. If the open fails, Firn skips the following command. Use
`./state` for an image whose filename is also a command. The CLI resolves
paths for `file.*` and screenshots relative to the calling shell. Direct
socket and MCP clients should pass absolute paths.

`file.save_as` makes the destination the working file. To export a separate
image while continuing to edit the current project, use `file.save_copy`.
It requires a different path and preserves the project name, undo history
and modified state. Its optional JPEG or WebP `quality` (1–100) applies only
to this copy. The desktop equivalent is **File > Save a Copy**.

`do` accepts a JSON object, `--file PATH`, stdin with `-` or `--file -`, or
separate `key=value` arguments. Values that parse as JSON keep their types.
Use `'text="135"'` to send digits as a string. Quote shell arguments that
include spaces. For example, either form below sets the layer name.

```sh
firn-cli do layer.properties 'name=First draft'
echo '{"name":"First draft"}' | firn-cli do layer.properties -
```

`image.resize` takes positive integer pixel dimensions. Give one dimension
to preserve proportions or both to request an exact size. To stretch one
axis only, include the existing size of the other axis from `state`.

Choose an instance with `--socket PATH`. A window started by `firn-cli --launch`
accepts the system pointer between scripted gestures. Set `FIRN_SHARED_INPUT=0`
before launching to reserve it for scripts. Starting `firn` directly with
`FIRN_DRIVE` reserves the pointer for automation by default. Set
`FIRN_SHARED_INPUT=1` to share it. Reusing a listener keeps its input mode.
**Save before running `firn-cli quit`**. It exits without prompting, discarding
unsaved work in every open tab.

## Working with visible controls

These calls work through the CLI, socket and MCP `do` tool. In a fresh editor,
the following sequence creates a document through the New Image dialog.

```sh
firn-cli --launch ui "new image"
firn-cli click "New image"
firn-cli ui
firn-cli click Width "New Image"
firn-cli do app.key key=A ctrl=true
firn-cli do app.type 'text="960"'
firn-cli click OK "New Image"
firn-cli state
```

`ui [query]` calls `app.ui` with an optional case-insensitive label substring.
Each entry in `controls` gives the exact `label`, its `window`, `enabled` and
`bounds` in logical window coordinates. Where available, `checked`, `open`
and `input` describe toggles, expandable items and editable fields. The
snapshot reads labels and geometry without reading text buffers. Some
custom controls, canvas gestures and native OS menus have no labeled entry.
Use `shot` for a visual check or `raw` for low-level steps such as
`firn-cli raw 'click 100 200' 'key z ctrl'`.

`click LABEL [WINDOW]` calls `app.click` with an exact label and optional
window. It inspects a fresh frame and checks the target again after moving
the pointer. Missing, ambiguous, disabled or covered targets fail. Use
`app.key` with `key` and optional `ctrl`, `alt`, `shift` booleans for shortcuts.
`app.type` requires a focused text field. Finish a popup before sending an
editing action. In Text Entry, Enter adds a line and Ctrl+Enter applies the
text. On macOS use Cmd+Enter. The driver's `ctrl` option maps to Command.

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

`describe` returns the version 2 catalogue of typed actions, parameter
schemas, tool names accepted by `tool.select` and inherited command names.
`list [query]` prints matching action names and summaries as text.
`describe NAME` returns a catalogue with one matching action.

## Replies

Actions return JSON. A successful edit replies with `{"ok":true}` and any
result fields. The CLI reports failures on stderr with a nonzero exit code.
The socket replies with `error <message>` in the response payload.

`state` retains the numeric `documents` count and adds an `open_documents`
array with stable session IDs, titles, paths, modified and active flags.
Use `firn-cli do file.activate id=1` with an ID from that array. Closing a
tab retires its ID. The active `image` includes the same ID, layer list,
history position, zoom, origin, canvas bounds and any selection bounds.
Each vector layer reports its `objects` count and whether it is `expanded`
in the Layers palette. `busy` and `job` describe background work. `popup`, `dialog`, `text_input`
and `shared_input` help identify what can receive input.

Rectangles use `[left, top, right, bottom]` with an exclusive bottom-right
edge. Selection bounds are image pixels. To locate an image point in the
window, multiply each coordinate by `image.zoom` and add `image.origin`.
Compare the result with `image.canvas` for clipping. For screenshot pixels,
multiply logical coordinates by `window.pixel_width / window.width` and
`window.pixel_height / window.height` respectively.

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
build/tools/firn-cli do file.save_copy '{"path":"kitten.png"}'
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
| `describe` | `{"query":"resize"}` filters the catalogue by name or summary. No arguments: every action's name and summary, grouped by prefix, plus the coordinate system, the `batch_safe` actions and the tool names. `{"action": "draw.path"}`: that action's full `input_schema`, defaults and examples. `{"legacy": true}` also lists the original's unschematized commands. |
| `do` | `{"action": NAME, "args": {...}}` runs one action and returns its JSON reply. A refusal comes back as a tool error (`isError`) carrying Firn's message, so the model can correct itself. `app.batch` makes several edits one atomic undo step. |
| `state` | What `firn-cli state` prints: documents, size, zoom, selection, history and the layer list. |
| `screenshot` | The window as it is drawn now, returned as MCP image content (`image/png`), for a model that can look at what it did. |

Installed archives include `share/firn/scripts/firn_mcp.py` and its
`drive.py` helper. Run the server with Python 3.10 or later. The default
installation layout finds the matching executable in `bin`. For a custom
layout, provide `--firn PATH`.

**Share a window with the CLI and a person.** Start Firn from the shell
first, then configure the MCP client with the same socket path. For example,
on Linux or macOS the following prints the path to use.

```sh
export FIRN_DRIVE="$(mktemp -d)/firn.sock"
firn-cli --launch
echo "$FIRN_DRIVE"
```

Pass `--socket PATH` to `scripts/firn_mcp.py`, replacing `PATH` with that
printed path. The server releases the connection between calls, so you can
alternate between a mouse, `firn-cli` and MCP. Check `state` before each edit
in case the active document changed. Disconnecting MCP leaves an attached
editor open. If MCP starts the editor itself, it closes it on exit.

Use `do` with `file.open`, `file.save_as` or `file.save_copy` to work with files.

**Default lifecycle.** Nothing starts until the first tool call. Then the server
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
| `--firn PATH`, `FIRN_BIN` | the `firn` program; otherwise the packaged executable, `PATH`, then `build/app/firn` |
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
