# Soloua codemode (LuaJIT) reference

`codemode` lets the model combine tool calls, filter large outputs, and keep state across calls using a small LuaJIT script. Only what the script explicitly emits returns to the model context; raw nested tool results never enter the conversation.

Soloua uses LuaJIT (Lua 5.1 + the `bit` library) as the language, with synchronous tool calls. This document describes the concrete interface.

## Lua 5.1 syntax

Scripts are Lua 5.1, not Python, JavaScript, or Lua 5.2/5.3/5.4:

- Bitwise operators (`&`, `|`, `~`, `<<`, `>>`) do not exist; use `bit.band`, `bit.bor`, `bit.bxor`, `bit.bnot`, `bit.lshift`, `bit.rshift`, and `bit.arshift`.
- `/` is the only division operator; there is no `//` integer division.
- Table unpacking is the global `unpack(t, i, j)`; `table.unpack` is `nil`.
- No `goto`, `table.move`, `math.type`, `utf8`, or `string.pack`.
- Arrays are 1-based (`#t`, `ipairs`, `t[1]`); use `~=` for inequality, `..` for concatenation, and `nil`/`true`/`false` (not `None`/`True`/`False`/`null`).
- String formatting is `string.format`; method calls use `:`.

A syntax error is reported as `Script error:`; the exact LuaJIT error message is kept so the model can fix the script.

## Input and options line

Tool parameters:

```json
{"code": "<raw LuaJIT source>"}
```

`code` is raw Lua source, not a Markdown code fence. The script runs as a Lua chunk, and a top-level `return` value is added to the output like `text()`.

A script may begin with an options comment line (it must be the first line):

```lua
-- @options: {"max_output_tokens": 2000, "timeout_ms": 60000}
for i = 1, 100 do text("line " .. i) end
return "done"
```

- `max_output_tokens`: default `10000`, non-negative safe integer; truncates script output (estimating 4 chars ≈ 1 token).
- `timeout_ms`: unset by default (the model decides whether to set it and how long to wait); positive integer up to `2147483647`. It is a **hard deadline** for the whole script, including blocking `tools.bash` calls; on expiry the parent directly kills the forked worker running the script.
- Unknown fields, invalid JSON, invalid values, an options line that is not first, or no script source after it all fail before execution.
- The `// @options: ...` prefix is also accepted as a compatibility alias; the standard form is the Lua comment `-- @options:`.

## Global interface

| Global | Purpose |
| --- | --- |
| `tools.<name>(args)` | Call a tool; `args` is a Lua table; returns synchronously or raises a Lua error |
| `text(value)` | Append a text output item; strings are emitted as-is, other values (table / number / boolean) serialize to JSON |
| `return value` | Top-level `return` is equivalent to appending `text(value)`; multiple return values become separate items in order |
| `print(...)` | Same as `console.log(...)`; only goes into `<console_output>`, never the terminal |
| `console.log/info/warn/error/debug(...)` | Append a console line to `<console_output>`; arguments are space-joined |
| `exit()` | End the script immediately with success, keeping output already produced |
| `store(key, value)` | Save a JSON value to the persistent store; `value == nil` deletes the key |
| `load(key)` | Read a value from the store (JSON → Lua); missing returns `nil` |
| `api(...)` | Query tool declarations: a tool name, `{query="...", limit?, namespace?}`, or a namespace (Soloua has no namespaces) |
| `ALL_TOOLS` | Array of all callable tools: `{ {name=..., description=...}, ... }`, including `define_tool`, custom tools, and post-cut `recall`, excluding `codemode` |
| `searchTools(query, opts?)` | Return tools ranked by relevance: `{ {name=..., description=...}, ... }`; `opts.limit` defaults to 8, and `opts.namespace` returns an empty table when it matches nothing in Soloua |
| `describeTool(name)` | Return a tool's full declaration string; unknown tools return `nil` |
| `describeNamespace(name)` | Soloua has no namespaces; always returns `nil` |

### Calling tools

Tools available in `tools`: `read`, `write`, `edit`, `bash`, `grep`, `find`, `ls`, `define_tool`, all custom tools, configured MCP tools, and `recall` after context compaction (`cut`). `codemode` itself and `subagent` are never offered to scripts; inside a `subagent` run the list is further narrowed by its `tools` allowlist.
**`codemode` itself cannot be called from a script** (doing so raises an error). Tool names fall back to a loose match ignoring case/punctuation, e.g. `tools.Bash` equals `tools.bash`.

Arguments are a Lua table with the same fields as the OpenAI tool schema:

```lua
local txt = tools.read({path = "README.md", offset = 1, limit = 80})
local res = tools.edit({
  path = "a.txt",
  edits = {
    {oldText = "old", newText = "new"},
    {oldText = "foo", newText = "bar"},
  },
})
local out = tools.bash({command = "make test", timeout = 30})
```

Return rules:

- `tools.bash(args)` returns a structured table, even for non-zero exit codes (without raising):
  ```lua
  {
    output = "combined stdout/stderr, up to 1 MiB",
    truncated = false,               -- whether output was head/tail-truncated over 1 MiB
    full_output_path = "...",        -- only when truncated=true and the full output was saved
    full_output_error = "...",       -- only when truncated=true and saving failed
    exit_code = 0,
    wall_time_seconds = 0.0,
  }
  ```
  When `output` exceeds 1MiB, the first and last 512KiB are kept with `[... N bytes omitted ...]` in the middle. A bash timeout or Ctrl-C interrupt is a tool execution failure and raises a Lua error (no structured value).
- Other tools (`read`/`write`/`edit`/`grep`/`find`/`ls`, plus post-cut `recall`) return text strings. Reading an image returns `Read image file [mime]` in Lua, and the image attachment is forwarded on the outer codemode/custom tool result.
- Tool validation failures, missing files, invalid regexes, tool timeouts, etc. raise a Lua error whose message is the tool error text. Use `pcall` to catch and continue:

```lua
local ok, value = pcall(function() return tools.read({path = "missing.txt"}) end)
local ls = tools.ls({path = "."})
return {ok = ok, err = value, ls = ls}
```

Every tool call is real and immediate; failure does not roll back side effects that already happened.

### Recall after compaction

After context compaction, the model tool list and codemode `tools.*` / `ALL_TOOLS` gain the native `recall` tool (absent before compaction; calling it errors):

```lua
local hit = tools.recall({query = "retry token refresh"})
local raw = tools.recall({index = 12, offset = 0, limit = 2000})
```

- `query`: case-insensitive keyword search over the full raw history (user/assistant text, assistant tool-call arguments, tool output), excluding recall's own calls and results. Returns up to 20 matching snippets, default 8000 chars, max 16000.
- `index`: 0-based index into the full `messages` array (the `#N` in summaries/ledgers; `#0` is system, readable range starts at `#1`); `offset` / `limit` paginate by characters and return a continuation offset hint when truncated.
- `#N` in returned text can be passed straight back to `recall({index=N})`.

### Custom tools

The model can call `define_tool` directly, or `tools.define_tool(args)` inside codemode, to define or replace a LuaJIT tool with `scope` `"project"` (default) or `"global"`:

```lua
-- define_tool's code runs in a separate sandbox with arguments in global args
local s = tools.read({path = args.path})
return "len=" .. #s
```

- Definition fields: `name` (valid identifier, cannot override built-ins), `description`, `parameters` (JSON Schema object), `code`.
- `scope`: `"project"` (default) saves the tool to `.soloua/tools.json` at the git root (or cwd outside git); `"global"` saves it to the user `tools.json` in the config dir so every session and project inherits it. Use `global` for reusable capabilities such as web search and `project` for project-specific workflows.
- A successful definition immediately writes the selected `tools.json`, reloads the `tools.json` layers, refreshes the tool schema and system prompt, and is callable on the next model request; codemode `tools.*` / `ALL_TOOLS` / discovery also include it (the currently running script uses the startup tool snapshot; new tools take effect on the next call). A failed write returns an error and leaves the tool registry unchanged.
- The `tools.json` files are the only custom tool source; session files never store definitions (legacy `custom_tools` fields are ignored and dropped on load). At startup, after `/resume`, after each successful `define_tool`, and on `/refresh tools`, layers are merged in order: config dir `tools.json`, git root `.soloua/tools.json`, cwd `.soloua/tools.json`. Later layers override same-named tools, so project tools shadow global ones. Invalid entries or names colliding with built-ins, MCP tools, or other custom tools are ignored. Defining a tool whose scope is shadowed by another scope leaves the shadowing tool active in the current project and adds a note to the result.
- Custom tools have the same sandbox limits, fork worker, JIT toggle, memory/output limits, and first-line `-- @options` (`timeout_ms` / `max_output_tokens`) as codemode; they have no `store`/`load`, cannot call `codemode`, and have an 8-level recursion guard.
- A direct custom tool call returns the script's `return`/`text()` items joined by lines, with console output in a `<console_output>` block, or `(no output)` when nothing was produced. Failure returns the error text, partial output, and a tool-call summary.

### Discovery API examples

```lua
-- Full declaration
local bash_doc = api("bash")
-- Search by keywords, returning the most relevant declarations
local help = api({query = "edit replace text", limit = 3})
-- Query several at once
local docs = api("read", "ls")
-- Walk every callable tool name
local names = {}
for _, t in ipairs(ALL_TOOLS) do names[#names + 1] = t.name end
return {bash_doc = bash_doc, help = help, docs = docs, names = table.concat(names, ",")}
```

The declaration format is commented tool documentation plus a Lua/TS-style signature, e.g.:

```
-- Read the contents of a file...
tools.read(args: { path: string, offset?: number, limit?: number }): string
```

## Output format

Success:

```text
Script completed
Wall time 0.1 seconds
Output:
<output>
```

Failure:

```text
Script failed
Wall time 0.1 seconds
Output:
<partial output produced>

Script error:
<error and traceback>

Tool calls made before the failure (they are not undone): read (ok), edit (error)
```

- Text items from `text()` / `return` are emitted in order. With more than one text item, each is preceded by `==> text N/M <==`.
- All `print` / `console.*` lines are grouped at the end:
  ```text
  <console_output>
  hi 2
  p
  </console_output>
  ```
- Code after `exit()` does not run; the status is `Script completed`.
- If script output exceeds `max_output_tokens`, the text body is truncated from both ends:

  ```text
  Warning: truncated output (original token count: 1234)
  Total output lines: 200

  <kept head>…N tokens truncated…<kept tail>

  [Full output: /path/to/soloua-codemode-....txt (read with offset/limit)]
  ```

  The full output is written under `$SOLOUA_TMPDIR`; if saving fails, the reason is shown instead.

## Persistent store

```lua
store("cursor", {page = 3, ids = {10, 20}})
local cur = load("cursor")       -- {page = 3, ids = {10, 20}}
store("cursor", nil)             -- delete
```

- Keys must be strings; values must be JSON-serializable. Empty Lua tables serialize to `{}`; tables keyed by consecutive positive integers `1..n` serialize to JSON arrays.
- Single value ≤ 262144 chars of JSON; all values total ≤ 1048576 chars of JSON.
- **Store writes commit only when the script succeeds**; on script failure (error, syntax error, timeout, interrupt), all `store()` changes from that run are discarded.
- Successfully committed stores live in the session file's `codemode_store` field and can be loaded by the next `codemode` call (including after restarting the session); the field is never sent to the chat endpoint.
- `/clear` clears the store but keeps custom tool definitions; project and global `tools.json` layers remain available to matching sessions and projects.

## Limits and sandbox

- **Memory**: a fresh `lua_State` per script with a custom allocator capped at 256MB; exceeding it raises `not enough memory` and fails the script.
- **Output**: `text()`, `return` values, and `console` calls combined are capped at 16MiB chars and 100000 items; exceeding it fails the script and keeps partial output.
- **Time and processes**: each script runs in a forked LuaJIT worker. The parent responds synchronously to `tools.*` over a pipe and collects streamed output; on `timeout_ms` expiry or Ctrl-C the parent directly `SIGKILL`s the worker and reaps it with `waitpid`, without instruction hooks and without disabling JIT (the LuaJIT compiler stays enabled). Without `timeout_ms` there is no active deadline (Ctrl-C still interrupts); nested `tools.*` calls (including blocking `bash` and custom tools) are bounded by the outer remaining deadline.
- **Sandbox environment**: each script gets its own environment table with `_G` pointing to it; `io`, `os`, `package`, `require`, `debug`, `ffi`, `jit`, `coroutine`, `dofile`, `loadfile`, `loadstring`, `getfenv`, `setfenv`, `collectgarbage`, and `newproxy` are not exposed, and `string.dump` is removed. JIT is enabled, but the Lua global `jit` table is hidden.
- **Available standard library**: a safe base subset, `string`, `table`, `math`, `bit`.
- **Synchronous tools / no parallel primitives**: `tools.*` calls are synchronous; there is no parallel call primitive. Wrap each call in `pcall` to keep successful results. A blocking `tools.bash` is truncated by the remaining script timeout and never exceeds `timeout_ms`.
- **No nested codemode**: scripts have no `tools.codemode`. Custom tools follow the same rule; custom tools may call each other (bounded by the 8-level depth limit).

## Interface notes

- Scripts are LuaJIT (Lua 5.1); top-level `return` can return multiple values, and `print` is a safe alias for `console.log`.
- `tools.*` calls are synchronous; use `pcall` to keep successful results. A blocking `tools.bash` is truncated by the remaining script timeout and never exceeds `timeout_ms`.
- Scripts run in a forked worker with JIT enabled; timeout/Ctrl-C kill the worker from the parent process.
- There is no `models.*` directory, no standalone `image()` tool, and no namespace object for MCP (`read` on an image file returns its text note and forwards the attachment with the outer tool result); MCP server tools appear individually as `mcp__<server>__<tool>` in `tools.*` and `ALL_TOOLS`, and `describeNamespace()` returns `nil`.
- Tool declaration signatures in results use a Lua/TS hybrid style; descriptions and parameter requirements match the tool schema.
