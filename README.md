# Soloua

A minimal coding agent in C99: a readline REPL, an OpenAI-compatible chat provider, built-in tools, and a LuaJIT codemode sandbox. In codemode the model writes a small Lua script that composes tool calls and filters large outputs inside the sandbox; only the script's output enters the conversation context.

[Chinese README](README.zh.md)

## Documentation

- [`docs/config.md`](docs/config.md) — config file, environment variables, and precedence
- [`docs/instructions.md`](docs/instructions.md) — AGENTS.md / CLAUDE.md instructions and custom slash commands
- [`docs/skills.md`](docs/skills.md) — Agent Skills discovery and invocation
- [`docs/mcp.md`](docs/mcp.md) — MCP stdio/HTTP servers and per-project configuration
- [`docs/plugins.md`](docs/plugins.md) — shared-library hook plugins and the C ABI
- [`docs/codemode.md`](docs/codemode.md) — LuaJIT codemode reference

- Single C99 binary linked against `libcurl`, `json-c`, `readline`, and `LuaJIT`; no framework, runtime dependency management, or daemon.
- readline REPL with slash commands and Tab completion; `-p/--prompt` runs one task and exits (non-interactive).
- OpenAI-compatible chat-completions provider; sessions live in `.soloua_sess.json` in the working directory.
- Basic tools: `read`, `write`, `edit`, `find`, `grep`, `ls`, `bash`. `read` supports text files and image attachments (JPEG, non-animated PNG, GIF, WebP, BMP detected by content).
- Agent Skills support (`SKILL.md` discovery, name/description/path injected into the system prompt, `/<skill>` invocation) and MCP servers over stdio or Streamable HTTP (`mcp.json` configuration; tools exposed to the model and codemode as `mcp__<server>__<tool>`).
- Hook plugins: local `.so` shared libraries exporting the C ABI in [`soloua_plugin.h`](soloua_plugin.h) can intercept `user_prompt`, `pre_tool`, `post_tool`, and `turn_end`; each hook runs in an isolated worker with hard timeouts and optional fail-closed denial.
- `define_tool`: the model can define/update its own LuaJIT tools during a session. New tools immediately appear in the tool schema and codemode's `tools.*`, and persist either in the project's `.soloua/tools.json` (`scope: "project"`, default) or globally in the config dir's `tools.json` (`scope: "global"`) for reusable cross-project capabilities.
- `codemode`: an embedded LuaJIT sandbox providing `tools.*`, `text()`, `return`, `print`/`console.*`, `exit()`, `store()`/`load()`, `api()`, `ALL_TOOLS`, `searchTools()`, `describeTool()`, output truncation, timeouts, memory limits, and commit-on-success store writes.
- `codemode` runs in a forked LuaJIT worker: JIT stays enabled, while `timeout_ms` and Ctrl-C kill the worker from the parent process without instruction hooks.
- Deterministic context compaction (no model call): the full history stays in the session; requests replace old messages with a summary. The summary preserves the first/current user request, file and action ledgers, kept reads, and whole working-set files; after a cut the model can use `recall` to retrieve original messages and tool outputs.

## Build

Dependencies:

- C99 compiler (GCC / Clang), GNU make, `pkg-config`
- Development headers: libcurl, json-c, readline, LuaJIT 2.1
  - Debian / Ubuntu:
    `sudo apt install build-essential pkg-config libcurl4-openssl-dev libjson-c-dev libreadline-dev libluajit-5.1-dev`
  - Alpine: `sudo apk add build-base pkgconf curl-dev json-c-dev readline-dev luajit-dev`
  - Void: `sudo xbps-install -S gcc make pkg-config curl-devel json-c-devel readline-devel luajit-devel`

```sh
make                # build ./soloua
make test           # offline end-to-end tests; no network or API key needed
make valgrind       # build ./soloua-debug and run a parallel Valgrind smoke suite
make install        # default $(PREFIX)/bin/soloua
make install DIR=$HOME/.local/bin
make clean
```

Default compiler flags are `-Wall -Wextra -O2 -std=c99 -march=native`. On a machine that does not support `-march=native`:

```sh
make CFLAGS="-Wall -Wextra -O2 -std=c99"
```

## Run

```sh
# Recommended: copy the example config and fill in your endpoint / api_key
mkdir -p ~/.config/soloua
cp config.example ~/.config/soloua/config
./soloua

# Or override temporarily with environment variables:
# export SOLOUA_ENDPOINT=https://your-endpoint/v1
# export SOLOUA_API_KEY=your-key-here
```

Start in the directory where you want the agent to work. Each startup begins a fresh session; Soloua does not auto-resume an old one. The current session lives in `.soloua_sess.json` in that directory, and previous sessions are archived under `.soloua_sessions/<session_id>.json`; use `/resume` (or `soloua -r` for the current `.soloua_sess.json`) to restore one explicitly.

You can pass one task with `-p/--prompt` and exit after one turn (answers and progress on stdout, banner on stderr; useful for pipes and scripts):

```sh
soloua -p "list every TODO and fix the easy ones" | tee report.txt
soloua -p '!make test'   # run a shell command directly; exit code is the command's
```

Non-interactive exit codes: `0` success, `1` request/model failure, `130` Ctrl-C, and `!cmd` returns the command's own exit code.

CLI options follow standard flags; positional arguments and unknown flags are errors. `-p` / `--prompt <text>` runs one task and exits; `-r` / `--resume` resumes the current `.soloua_sess.json` before running; `-c` / `--config <path|schema|show|init>` runs a config command; `-h` / `--help` prints usage and the REPL command list; `-V` / `--version` prints the version. Configuration is self-describing: `soloua -c path` shows lookup order and load state, `soloua -c schema` lists every key/type/default/environment variable, `soloua -c show` prints effective values with their sources (never the API key), and `soloua -c init` prints a commented template.

### Environment variables

| Variable | Meaning | Default |
| --- | --- | --- |
| `SOLOUA_API_KEY` | Sent as `Authorization: Bearer ...` | unset |
| `SOLOUA_ENDPOINT` | OpenAI-compatible API base URL (placeholder default; configure your own) | `https://example.com` |
| `SOLOUA_MODEL` | Model ID (placeholder default; configure your own) | `model-id` |
| `SOLOUA_REASON` | `reasoning_effort` | `high` |
| `SOLOUA_TEMP` | Sampling temperature | `0.7` |
| `SOLOUA_TIMEOUT` | Default timeout for one shell command (seconds); `<=0` disables the limit | `120` |
| `SOLOUA_SYSPROMPT` | Fully replaces the built-in system prompt | built-in |
| `SOLOUA_TMPDIR` | Temp directory (truncated bash output, full codemode output) | `$TMPDIR/soloua` or `/tmp/soloua` |
| `NO_COLOR` | Any value disables ANSI color | unset |
| `SOLOUA_SHELL` | Shell used by the bash tool (overrides config `shell`) | config/automatic |
| `SHELL` | Fallback when `shell` is unset and `/bin/bash` is unavailable | `/bin/bash` |
| `SOLOUA_CONFIG` | Config file path; when unset reads `$XDG_CONFIG_HOME/soloua/config` or `~/.config/soloua/config` | unset |
| `SOLOUA_MCP_CONFIG` | Extra MCP `mcpServers` JSON config file (loaded last, can override other config) | unset |
| `SOLOUA_CONTEXT_WINDOW` | Model context window (tokens or `64k`; `auto` reads `/models`, falling back to 128000) | config/auto |
| `SOLOUA_RESERVE_TOKENS` | Tokens reserved for the reply | `16384` |
| `SOLOUA_CUT_AT` | Compaction trigger ratio (0 < cut_at <= 1) | `1.0` |
| `SOLOUA_USER_AGENT` | Request `User-Agent` identifying the client | `soloua/0.1.1` |
| `SOLOUA_SESSION_HEADER` | Header carrying the stable session ID; empty string disables it | `x-opencode-session` |

All regular settings can be put in the config file (default `~/.config/soloua/config`, or `SOLOUA_CONFIG`): `endpoint`, `api_key`, `model`, `reasoning_effort`, `temperature`, `timeout`, `system_prompt`, `tmpdir`, `user_agent`, `session_header`, `context_window`, `reserve_tokens`, `cut_at`, `shell`, `no_color`. The copyable template [`config.example`](config.example) is generated by `soloua -c init`; run `soloua -c schema` or `soloua -c show` (or `/config` in the REPL) to inspect the compiled binary's own schema and effective values. Matching environment variables (plus `NO_COLOR` / `SHELL` / `TMPDIR`) override the config file. Full reference: [`docs/config.md`](docs/config.md).

Explicit `model` / `temperature` / `reasoning_effort` values from the config file or environment override the session file at startup; otherwise the session file wins. `/endpoint` and `/api_key` only change the current process.

Each session stores a stable `session_id` (UUID) in `.soloua_sess.json` and sends it with the `x-opencode-session` header (for `/chat/completions` and `/models` provider requests alike); it is never put in the request body. Explicitly resuming the same session keeps the ID; plain startup always creates a fresh ID; `/clear` rotates it when starting a new conversation. The request `User-Agent` defaults to `soloua/0.1.1` (not libcurl's default). Both are configurable in the config file or environment.

### REPL and commands

```text
> /help
> /quit
> /clear                 # clear conversation, codemode store, and compaction; keep system prompt and custom tools
> /new [name]            # start a new session (optional display name); old session stays in .soloua_sessions/
> /resume [id|name]      # list sessions or resume one by id / name
> /fork [name]           # continue in a copy of the current session (original unchanged)
> /export [path]         # export session: HTML by default; .md / .json by extension
> /usage                 # show accumulated token usage for this session
> /skills                # list discovered Agent Skills
> /mcp                   # list MCP servers and tools
> /plugins               # list hook plugins and load errors
> /refresh [tools|mcp|skills]  # reload runtime registries (default: all)
> /compact               # compact old conversation deterministically now (no model call)
> /context               # show context_window, budget, current estimate, and compaction state
> /models                # list models offered by the endpoint
> /model [id]            # show or switch the model (free switching within the session)
> /reasoning [level]     # show or set reasoning_effort (e.g. minimal/low/medium/high)
> /api_key your-key      # set/show key (never echoes the plaintext)
> /endpoint https://...  # set/show endpoint
> /temperature 0.3       # show or set sampling temperature
> /name my-session       # show or set the current session display name
> !git status            # local shell, bypassing the model
> Long tasks can end with a backslash \
  and continue on the next line
```

A trailing backslash joins the next input line with a newline.

- `/model [id]` shows or switches the model for the current session; the next request uses it immediately, the auto context_window cache is probed again, and conversation history is kept. In the REPL, `/model <Tab>` completes model IDs from the `/models` list cached at startup (and refetched by `/endpoint`).
- Tab completion also covers command arguments: `/resume <Tab>` completes archived session IDs, `/refresh`, `/config`, `/reasoning`, and `/api_key` complete their fixed values, and `/export <Tab>` keeps readline filename completion. Other built-in command arguments no longer fall back to listing files in the current directory.
- `/reasoning [level]` shows or sets `reasoning_effort` (server-supported values such as `minimal`, `low`, `medium`, `high`); it is an alias for `/reasoning_effort`.
- `/temperature [value]` shows or sets the sampling temperature sent with requests; non-numeric or non-finite values are rejected with a diagnostic.
- `/name [name]` shows or sets the session display name, saved in `.soloua_sess.json` (`name`) and never sent to the endpoint; `/new` and `/clear` clear the old name.
- `/new [name]`, `/resume [id|name]`, `/fork [name]`, and `/export [path]` manage sessions. Besides the active `.soloua_sess.json`, each session is mirrored to `.soloua_sessions/<session_id>.json`. `/resume` without arguments lists sessions newest first with date/time, session id, display name, message count, and a one-line summary of the first user prompt (fresh sessions without any user/assistant messages are neither archived nor listed); after a successful resume it shows the session id/name plus the last few lines of the last user message and assistant reply. `/fork` creates a new session_id with the current messages, tools, and settings. `/export` writes `.json` or `.md` by extension, otherwise a standalone HTML page.
- `/usage` shows accumulated `requests`, `prompt_tokens`, `completion_tokens`, `total_tokens`, and `cached_tokens` in the session's `usage` field (never sent to the endpoint; reset by `/new` and `/clear`).
- `/refresh [tools|mcp|skills]` reloads runtime registries without restarting: `tools` re-reads the custom `tools.json` layers, `mcp` shuts down and reconnects all configured MCP servers (then reloads custom tools so name conflicts are recomputed), and `skills` rescans the skill directories. No argument (or `all`) refreshes all three. Refreshed tools and skills update the tool schema and system prompt for the next model request.
- Arbitrary `/parameter` settings are not supported; unknown slash commands print `unknown command: ...`.
- At startup, the built-in system prompt gets an environment block: `cwd`, `OS`, current shell, date, and git root. It also auto-loads the config dir's `AGENTS.md` (default `~/.config/soloua/AGENTS.md`) and `AGENTS.md` from each directory between git root and cwd (falling back to `CLAUDE.md` where absent). Each file is capped at 32KB and the total at 64KB. Setting `system_prompt` / `SOLOUA_SYSPROMPT` to fully replace the built-in prompt skips this injection. See [`docs/instructions.md`](docs/instructions.md).
- Custom slash commands: put a Markdown file in the config dir's `commands/NAME.md` (default `~/.config/soloua/commands/`) or project `.soloua/commands/NAME.md` (git root and cwd) to add `/NAME`. Front matter between `---` lines may set `description:`; `$ARGUMENTS` in the body is replaced with the command arguments (without `$ARGUMENTS`, arguments are appended after the body). Custom commands appear in `/help` and Tab completion and cannot override built-ins. See [`docs/instructions.md`](docs/instructions.md).
- Config comes from a classic Unix-style line-based `key = value` file with `#` comments (see [`config.example`](config.example)); environment variables override the file. Context keys are `context_window`, `reserve_tokens`, `cut_at`. `context_window` defaults to `auto`: on first need it reads the current model's `context_length` from `/models` (also recognizing `context_window`, `max_context_length`, `max_model_len`, `context_size`, and `top_provider.context_length`), falling back to 128000.
- All provider request failures (`POST /chat/completions`, `GET /models`, including `context_window=auto` probing) emit one diagnostic line: `--- provider error: <METHOD> <URL> -> HTTP <status>: <body snippet>`; network errors show the curl reason, and a success that fails to parse shows `invalid response`. `/models` failures or empty lists no longer stay silent.
- The REPL uses readline; `/` commands support Tab completion (e.g. `/he<Tab>` becomes `/help`; multiple matches list candidates). Other input still uses readline's default filename completion.
- Tasks starting with a leading space bypass readline history, handy for temporary tasks.
- Ctrl-C never kills the agent: while a command runs it kills the process group and reports 130; while waiting on the API it abandons that request; halfway through a line it clears the current line.

## Skills and MCP

### Skills

Soloua supports the Agent Skills `SKILL.md` format. At startup and on `/refresh skills` it scans:

- Config dir `skills/<name>/SKILL.md` (default `~/.config/soloua/skills/`)
- `.agents/skills/<name>/SKILL.md` and `.soloua/skills/<name>/SKILL.md` at git root and cwd

The directory name is the default skill name; `SKILL.md` may open with `---` front matter providing `name:` and `description:`. The system prompt only injects each skill's name, description, and `SKILL.md` path without preloading the body; the model reads it with the `read` tool when relevant. `/skills` lists discovered skills; `/<skill-name> [arguments]` sends a task asking the model to use that skill with the arguments. A project skill overrides a same-named user skill. See [`docs/skills.md`](docs/skills.md) for the full discovery order and format.

### Plugins

Soloua loads local shared-library hook plugins from config dir `plugins/`, git root `.soloua/plugins/`, and cwd `.soloua/plugins/` (same-named plugins are overridden by later directories). Plugins export fixed C hook symbols from `soloua_plugin.h` for `user_prompt` (rewrite user input), `pre_tool` (deny dangerous tool calls), `post_tool` (rewrite/redact tool results), and `turn_end` (notifications and summaries). Each hook runs in a fresh worker process with a hard timeout; hooks can call Soloua tools synchronously through the `soloua_api` vtable, and tool calls made from hooks do not re-trigger hooks. Failures are reported and ignored by default, or deny `pre_tool` when the plugin advertises `SOLOUA_PLUGIN_FAIL_CLOSED`. `/plugins` lists loaded plugins, hooks, paths, and load errors. See [`docs/plugins.md`](docs/plugins.md) for the ABI, event schemas, failure rules, and macOS notes.

### MCP

Soloua includes a minimal MCP client supporting stdio and Streamable HTTP servers. Configuration uses the standard `mcpServers` JSON format. It reads, in order, config dir `mcp.json`, git root and cwd `.mcp.json` / `.soloua/mcp.json`, then the file named by `SOLOUA_MCP_CONFIG` (later definitions override same-named servers):

```json
{
  "mcpServers": {
    "files": {
      "command": "npx",
      "args": ["-y", "@modelcontextprotocol/server-filesystem", "/path/to/notes"],
      "env": {"SOME_VAR": "value"}
    },
    "gateway": {
      "url": "http://127.0.0.1:8080/mcp",
      "headers": {"Authorization": "Bearer token"}
    }
  }
}
```

At startup and on `/refresh mcp` it connects to all configured servers (spawning stdio children or POSTing JSON-RPC to HTTP URLs), performs the `initialize` / `notifications/initialized` handshake, and calls `tools/list`; refreshing stops existing servers first. Each server tool's inputSchema goes into the model tool schema, with names normalized to `mcp__<server>__<tool>`. The model can call these tools directly, and codemode scripts can call `tools.mcp__<server>__<tool>(args)`; `/mcp` lists servers and tools. Server stderr is inherited by the terminal; startup or protocol failures print diagnostics without blocking soloua from starting. MCP resources/prompts and internal sampling/roots are not implemented yet. See [`docs/mcp.md`](docs/mcp.md) for per-project config, HTTP session handling, naming, results, and limitations.

## Tools

The model can directly call 9 built-in tools (plus any custom tools defined via `define_tool`); after context compaction (`cut`) the extra `recall` tool becomes available. Codemode scripts can call every tool except `codemode` (including `define_tool`, custom tools, and post-cut `recall`):

| Tool | Parameters | Behavior |
| --- | --- | --- |
| `read` | `path`, `offset?`, `limit?` | Read a text file (1-indexed line offset; output truncated to 2000 lines or 50KB with a continuation offset hint) or an image (JPEG/PNG/GIF/WebP/BMP attached as an OpenAI-compatible image part; up to 4.5 MiB base64) |
| `write` | `path`, `content` | Overwrite/create a file, creating parent directories |
| `edit` | `path`, `edits:[{oldText,newText}]` | Exact replacement on the original file; each `oldText` must be unique and edits non-overlapping; preserves BOM and CRLF; also accepts a top-level single `oldText/newText` |
| `bash` | `command`, `timeout?` | `$SHELL -c`, merged stdout/stderr, separate process group killed on timeout; model sees the last 2000 lines/50KB and full output is saved to a temp file; subprocess environment drops names containing `KEY`, `SECRET`, `TOKEN`, `PASSWORD` (case-insensitive) |
| `grep` | `pattern`, `path?`, `glob?`, `ignoreCase?`, `literal?`, `context?`, `limit?` | POSIX regex (or literal) line search respecting `.gitignore`, skipping `.git` and binary files; long lines truncated to 500 chars |
| `find` | `pattern`, `path?`, `limit?` | Glob file/directory search respecting `.gitignore`, printing relative paths |
| `ls` | `path?`, `limit?` | Sorted directory listing, directories suffixed `/`, includes dotfiles |
| `define_tool` | `name`, `description`, `scope?`, `parameters?`, `code` | Define/replace a custom LuaJIT tool; `scope`: `"project"` (default) writes `.soloua/tools.json` at the git root (or cwd outside git), `"global"` writes the config dir's `tools.json`; immediately added to the model tool schema and codemode `tools.*` |
| `codemode` | `code` | Run a script in a forked LuaJIT sandbox; see below and [`docs/codemode.md`](docs/codemode.md) |
| `recall` | `query?`, `index?`, `offset?`, `limit?` | Only after context compaction: keyword-search the full history or read one original message/tool output by `#index`; `offset/limit` paginate, default 8000 chars, max 16000 |

Truncation: `read` keeps the head (line/byte limits), `bash` keeps the tail, and either writes the full content to `$SOLOUA_TMPDIR` with a path hint when over 50KB. `bash` inside codemode returns a structured value:

```lua
{ output = "...", truncated = false, full_output_path = "...", full_output_error = "...",
  exit_code = 0, wall_time_seconds = 0.0 }
```

`output` is at most 1MiB (keeping the first/last 512KiB with an omission marker in the middle, `truncated=true`, and `full_output_path`). Non-zero exit codes still return the structured value (`exit_code != 0`) so scripts can decide; timeout/interrupt raises a tool error.

`.gitignore` supports common patterns: `#` comments, `!` negation, trailing `/` directory matching, leading `/` anchoring, `*.ext` at any depth, `dir/**`, etc.; traversal skips `.git`.

### Context compaction and recall

Soloua has deterministic context compaction (no model call):

- The session's `messages` always keeps the full original history; the `compaction` field stores `summary`, `stable_prefix`, `first_kept_index` (and `tokens_before`) and is never sent to the provider.
- Before each request the input budget is `context_window - reserve_tokens`, then `cut_at` plus a 2% trigger margin forms a band; when the current estimate (system prompt + tools schema + projected messages, estimated at chars / 4) exceeds the band, it cuts automatically. `/compact` forces a manual cut.
- The cut keeps the latest user turn native when it fits the tail budget `min(25000, room / 2)` tokens (with a 2.5x oversized tolerance); otherwise it scans newer messages down to a protocol-safe boundary. Boundaries only fall on user/assistant messages, never splitting an assistant's `tool_calls` from their tool results. The carried target is `base + min((room - base) / 4, before - base, summary cap)`: `base` is mandatory system/tools plus the kept native tail, and the summary uses the remaining historical allowance instead of targeting a fixed fraction of the band.
- The summary is built deterministically from history: a cache-stable `stable_prefix` starts with the previous compaction's dialogue prefix unchanged and only appends newly compacted excerpts (consolidating when it reaches half the summary budget); the volatile tail holds the first and current user request (long text keeps head/tail), file ledger (read/write/edit, newest operation first, at most 60 lines, failed writes/edits omitted), action ledger (other tool calls, at most 30 lines, flattened/truncated arguments, bash includes the last 3 output lines), kept reads (recent whole-file reads not later written/edited and still matching disk), **whole working-set files** (files successfully written/edited since the last user request, plus files read twice or more whose disk contents still match; only included if they fit the summary budget), and dialogue excerpts within the remaining budget. All locators use `#index` into the full `messages` array.
- After a cut, `recall` automatically appears in the tool schema, codemode `tools.recall`, and `ALL_TOOLS`; `/clear` removes `compaction` and `recall`. `recall({query})` does case-insensitive keyword search (excluding recall's own calls, max 20 matches, default 8000 chars); `recall({index, offset?, limit?})` reads one message and provides a continuation offset hint when truncated.

### Custom tools (`define_tool`)

The model can call `define_tool` at any time to turn a repeated workflow into a named tool:

```json
{
  "name": "word_count",
  "description": "Count whitespace-separated words in text.",
  "parameters": {
    "type": "object",
    "properties": {"text": {"type": "string"}},
    "required": ["text"]
  },
  "code": "local n = 0\nfor _ in string.gmatch(args.text, \"%S+\") do n = n + 1 end\nreturn {words = n}"
}
```

- `name` must be a valid identifier (letters/digits/underscore, starting with a letter or underscore, max 64) and must not collide with a built-in or another custom tool except for case/punctuation differences; redefining a same-named custom tool in the same scope updates it.
- `scope` is `"project"` (default) or `"global"`. `project` saves to `.soloua/tools.json` at the git root (or cwd outside git); `global` saves to the config dir's `tools.json` so every session and project inherits it. Use `global` for reusable capabilities such as web search and `project` for project-specific workflows.
- A new tool is immediately saved to the selected `tools.json` and reloaded, updates the `tools` schema, and refreshes the system prompt. The next model request can call it directly, and codemode scripts can call `tools.<name>(args)`.
- Custom tool code is a LuaJIT chunk with arguments in the global `args` table; it can use `tools.*` (not codemode or store/load; post-cut `tools.recall` included), `text()`, `return`, `print`/`console.*`, `exit()`, `api()`, and discovery APIs. It runs in the same fork sandbox with the same 256MB memory / 16MiB output limits, first-line `-- @options` (`timeout_ms`/`max_output_tokens`), and an 8-level recursion guard.
- Direct custom tool results are the script body text (`return`/`text()` items joined by lines, console output in a `<console_output>` block); failures include the error and a tool-call summary.
- Definitions are never sent to the provider, and session files never store custom tools: the `tools.json` files are the only source. Layers are merged in order: config dir `tools.json`, git root `.soloua/tools.json`, then cwd `.soloua/tools.json`; later layers override same-named tools, so project tools shadow global ones. Startup, `/resume`, each successful `define_tool`, and `/refresh tools` reload the layers. Invalid or colliding entries are ignored, `/clear` keeps custom tools, and a failed write returns an error without changing the tool registry. Commit `.soloua/tools.json` with a project if it should be shared, and review it before running Soloua in an untrusted repository.

## LuaJIT codemode

The `codemode` `code` parameter is **raw Lua 5.1 (LuaJIT) source** (not a code fence, not a JSON-encoded script string, not Python or Lua 5.2+). The system prompt and tool schema state the Lua 5.1 rules explicitly (no `//`, `&`, `|`, `~`, `<<`, `>>`, `goto`, or `table.unpack`; use `bit.*` and global `unpack`), and syntax errors repeat a short Lua 5.1 hint. It runs as a Lua chunk, and a top-level `return` becomes the output.

```lua
-- Example: read a file, filter, and return only the summary to the model
local txt = tools.read({path = "src/main.c"})
local lines = {}
for line in txt:gmatch("[^\n]+") do
  if line:find("TODO") then lines[#lines + 1] = line end
end
return {count = #lines, lines = lines}
```

```lua
-- Example: compose tools + a persistent cursor (committed only on success)
local page = load("page") or 1
local r = tools.bash({command = "seq " .. page .. " " .. (page + 4)})
store("page", page + 5)
local ok, missing = pcall(function() return tools.read({path = "nope.txt"}) end)
text(r.output)
console.log("next page", page + 5, "missing?", not ok)
```

Core contract (see [`docs/codemode.md`](docs/codemode.md) for details):

- **Globals**: `tools.<name>(args)` (built-ins, `define_tool`, custom tools, and MCP tools), `text(value)`, `return value`, `print(...)`, `console.log/info/warn/error/debug(...)`, `exit()`, `store(key, value)` / `load(key)`, `api(...)`, `ALL_TOOLS`, `searchTools(query, opts)`, `describeTool(name)`, `describeNamespace(name)`.
- **First-line options**:
  ```lua
  -- @options: {"max_output_tokens": 10000, "timeout_ms": 60000}
  ```
  `max_output_tokens` defaults to 10000 (estimated at 4 chars/token); `timeout_ms` is unset by default (the model decides whether/how long to wait). When set, it is a hard deadline for the whole script including blocking `tools.bash`. The option line must be first, otherwise the script fails before running.
- **Only script output returns to the model**: `text()` / `return` text items are emitted in order (with `==> text N/M <==` when multiple), `print`/`console.*` go into `<console_output>`; raw nested tool results never enter the conversation.
- **Result format**: `Script completed` / `Script failed` + `Wall time X seconds` + `Output:`; failures keep partial output and add `Script error:` plus a summary of executed tool calls (tool side effects are not rolled back).
- **Sandbox**: fresh Lua state per run; available base functions (`assert/error/ipairs/next/pairs/pcall/rawequal/rawget/rawset/select/setmetatable/getmetatable/tonumber/tostring/type/unpack/xpcall`), `string`, `table`, `math`, `bit`; **no** `io`, `os`, `package`, `require`, `debug`, `ffi`, `jit`, `coroutine`, `dofile/loadfile/loadstring/getfenv/setfenv`. The outside world is reachable only through tools. `print` is safe and goes only to `<console_output>`.
- **Limits**: 256MB memory (custom allocator); up to 16MiB / 100000 output items; store value ≤ 256KiB JSON and total ≤ 1MiB; a crash/timeout in a nested script cannot take down the main process.
- **Fork worker + JIT enabled**: each script runs in a forked process; the parent handles `tools.*` over a pipe and collects streamed output. `timeout_ms` or Ctrl-C makes the parent `SIGKILL` the worker (the Lua sandbox hides `jit`, but the LuaJIT compiler stays enabled). Without `timeout_ms` no active deadline is imposed (Ctrl-C still interrupts).
- **Synchronous tools**: `tools.*` calls are synchronous; use `pcall` to keep successful results when one call fails. Soloua sends images only as attachments produced by `read` (nested codemode reads forward attachments on the outer tool result); there is no standalone image tool, no model directory, and no namespace object for MCP. MCP server tools appear individually as `mcp__<server>__<tool>` in `tools.*`, `ALL_TOOLS`, and the discovery APIs, while `describeNamespace()` always returns `nil`.

## Sessions

`.soloua_sess.json` stores the current session: `session_id` (for the `x-opencode-session` header, rotated by `/new` and `/clear`), `name`, model parameters, full message list (including assistant `tool_calls`, reasoning fields, tool results and image attachments), `usage` token totals, `compaction` state, `codemode_store`, and the current `tools` schema. It is written after every message, tool result, store change, tool schema change, compaction, or usage update, and mirrored to `.soloua_sessions/<session_id>.json` for `/resume` and `/fork`. Startup never auto-resumes; a previous `.soloua_sess.json` is preserved in `.soloua_sessions/` before a fresh session replaces it. It contains the full conversation and may include secrets; **do not commit it** (the repo `.gitignore` excludes `.soloua_sess.json` and `.soloua_sessions/`). Do not run two `soloua` processes in the same directory concurrently.

## Tests

```sh
make test
```

`test.sh` runs `tests/soloua_tests.py`: it starts a local mock OpenAI endpoint and scripts model responses, covering provider request schema, REPL commands, session resume/clear, basic tools, `define_tool` custom tools (direct calls, codemode calls, schema updates, project/global `tools.json` layering and persistence, timeout, recursion guard), LuaJIT codemode (fork worker tool bridge, store, discovery, options, timeout/memory/output limits, error format, sandbox escape surface, SIGINT), bash truncation/timeout, context configuration (file/env/API context_window and 128K fallback), automatic/manual compaction, whole working-set carrying, recall (query/index/codemode), Agent Skills discovery and invocation, hook plugins (ABI compile, discovery/override, prompt rewrite, pre/post tool decisions, codemode structured redaction, hook tool bridge bypass, turn_end summary, fail-open/fail-closed, timeout, broken library), MCP stdio and Streamable HTTP servers (initialize/tools/list/tools/call, headers, session id, JSON and SSE responses, codemode invocation), etc. No network or API key required.

## Troubleshooting

| Symptom | Cause / fix |
| --- | --- |
| Missing headers or `pkg-config` can't find packages | Install libcurl / json-c / readline / LuaJIT development packages |
| `Illegal instruction` | Default `-march=native`; rebuild with `make CFLAGS="-Wall -Wextra -O2 -std=c99"` |
| Request fails | Check the printed `--- provider error: <METHOD> <URL> -> ...` line (status/body/curl reason); verify `SOLOUA_ENDPOINT` (including a version prefix such as `/v1`), `SOLOUA_API_KEY`, `SOLOUA_MODEL`, or use `/models` |
| Model keeps hitting timeouts | Raise `SOLOUA_TIMEOUT`, or have the model run long jobs in the background with `nohup ... &` and poll |
| codemode timeout / out of memory | Adjust `timeout_ms`/`max_output_tokens` via `-- @options`, or filter/aggregate large results inside the script; hard memory limit is 256MB per script |
| Session looks stale | State is in `.soloua_sess.json`; change directory, use `/clear` / `/new`, or switch with `/resume` |
| Cannot write temp files | Check `SOLOUA_TMPDIR` permissions; if `/tmp` is full, full output cannot be saved |

## Credits

- [Solo-C](https://github.com/luxferre/solo-c) (Luxferre, public domain): design source for single-file coding agent, readline REPL, fork+curl provider shim, sessions, and Ctrl-C handling.
- [pi](https://github.com/earendil-works/pi) (earendil-works): codemode tool bridge, options line, output format, discovery API, store, and limits philosophy.
- [LuaJIT](https://luajit.org/) (Mike Pall): embedded Lua runtime.

## License

Soloua is licensed under the GNU General Public License v3.0 (GPLv3). See [`LICENSE`](LICENSE).
