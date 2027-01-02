# Soloua

A minimal coding agent in C99: a readline REPL, an OpenAI-compatible chat provider, built-in tools, and a LuaJIT codemode sandbox. In codemode a small Lua script is written by the model to compose tool calls and filter large outputs inside the sandbox; only the script output enters the conversation context.

[Chinese README](README.zh.md)

## Documentation

| Document | Scope |
| --- | --- |
| [`docs/config.md`](docs/config.md) | Config file, environment variables, precedence, introspection |
| [`docs/instructions.md`](docs/instructions.md) | AGENTS.md / CLAUDE.md instructions and custom slash commands |
| [`docs/skills.md`](docs/skills.md) | Agent Skills discovery and invocation |
| [`docs/mcp.md`](docs/mcp.md) | MCP stdio / Streamable HTTP servers and per-project configuration |
| [`docs/plugins.md`](docs/plugins.md) | Shared-library hook plugins and the C ABI |
| [`docs/codemode.md`](docs/codemode.md) | LuaJIT codemode, custom tools, limits, and sandbox contract |
| [`docs/subagent.md`](docs/subagent.md) | `subagent` delegation: fresh context, resumable sessions, background jobs, model and tool scope |
| [`docs/library.md`](docs/library.md) | `libsoloua` shared/static engine library: API, events, operations, linking |
| [`docs/web.md`](docs/web.md) | `soloua-web` browser front end: panes, sessions, worker protocol, HTTP API |

## Features

- Single C99 binary linked against `libcurl`, `json-c`, `readline`, and `LuaJIT`; no framework, runtime dependency manager, or daemon.
- The engine is also a library (`libsoloua.so`, plus `libsoloua.a`, public header `libsoloua.h`); the REPL and the browser front end (`soloua-web`) are thin front ends dynamically linked against it that use only the public interface (see [`docs/library.md`](docs/library.md)).
- `soloua-web`: a localhost browser UI with a workspace picker, session picker, chat view with streamed text, reasoning and tool cards, an optional compact transcript that folds tool cards and reasoning into tight summary rows, image attachments in the composer, and multiple parallel panes (like tmux windows, several per workspace) (see [`docs/web.md`](docs/web.md)).
- readline REPL with persistent history, slash commands, and Tab completion; `-p/--prompt` runs one task and exits.
- OpenAI-compatible chat-completions provider with SSE streaming by default (plain JSON responses still accepted); one session per working directory.
- Built-in tools: `read`, `write`, `edit`, `find`, `grep`, `ls`, `bash`; `read` also attaches images (JPEG, non-animated PNG, GIF, WebP, BMP detected by content).
- Agent Skills (`SKILL.md`), MCP servers (stdio and Streamable HTTP), and local C ABI hook plugins (`user_prompt`, `pre_tool`, `post_tool`, `turn_end`).
- `define_tool` custom LuaJIT tools persisted in project or global `tools.json`.
- Deterministic context compaction (no model call); full history is kept and `recall` retrieves compacted messages and tool outputs.
- `subagent` delegation: a forked agent turn with its own context, resumable pinned session, background jobs you can wait on, cancel or follow up, model override and per-call tool allowlist (see [`docs/subagent.md`](docs/subagent.md)).

## Build

Dependencies: a C99 compiler (GCC / Clang), GNU make, `pkg-config`, and development headers for libcurl >= 7.16.2, json-c >= 0.13, readline, LuaJIT >= 2.1. Git checkouts also need `autoconf` (including `autoheader`) to generate `./configure` and `config.h.in`; release tarballs ship both.

```sh
# Debian / Ubuntu
sudo apt install build-essential pkg-config autoconf libcurl4-openssl-dev libjson-c-dev libreadline-dev libluajit-5.1-dev
# Alpine:  sudo apk add build-base pkgconf autoconf curl-dev json-c-dev readline-dev luajit-dev
# Void:    sudo xbps-install -S gcc make pkg-config autoconf curl-devel json-c-devel readline-devel luajit-devel
# macOS (Homebrew): brew install libcurl json-c readline luajit autoconf

./autogen.sh        # git checkout only: generate ./configure and config.h.in from configure.ac
./configure         # detect host/compiler/dependencies and generate Makefile and config.h
make                # build libsoloua.so / .dylib, libsoloua.a, ./soloua, and ./soloua-web
make test           # offline end-to-end tests; no network or API key required
make sanitize       # ASan + UBSan build and full test run
make coverage       # gcov line/branch report with regression floors
make valgrind       # ./soloua-debug and a parallel Valgrind smoke suite
make valgrind-full  # broader Valgrind suite with fd leak checks
make install        # installs to the dirs from --prefix/--bindir/--libdir/--includedir
make dist           # release tarball (needs a git checkout) with ./configure and config.h.in
make distcheck      # build and test the release tarball
make clean          # remove build artifacts; make distclean also removes Makefile/config.h/config.status
```

`./configure` always uses `-std=c99 -Wall -Wextra -Wstrict-prototypes -Wmissing-prototypes -Wformat=2 -Wundef -Wshadow`; `CFLAGS` defaults to `-O2` and only carries optimization tuning (`./configure CFLAGS="-O0 -g"` keeps the warnings and C99 mode). Binaries are portable by default: pass `--enable-native` to add `-march=native` for the build machine CPU. Install locations follow `./configure --prefix=... --bindir=... --libdir=... --includedir=...` (or `make install BINDIR=... LIBDIR=... INCDIR=... DESTDIR=...`). Pass `CC=<cross compiler>` to select the target; the host OS used for library names and linker flags comes from `${CC} -dumpmachine`.

Check the Clang build with `make clean && make CC=clang test`. `make sanitize` leaves LeakSanitizer off because it needs `ptrace` and fails in restricted containers; `make valgrind` and `make valgrind-full` cover leaks instead. `make valgrind-full` skips tests with wall-clock timeout assertions, which are too tight under Valgrind.

## Quick Start

```sh
mkdir -p ~/.config/soloua
cp config.example ~/.config/soloua/config   # set endpoint, api_key, model
./soloua
```

Start Soloua in the directory where the agent should work. Endpoint, key, and model may instead be supplied through `SOLOUA_ENDPOINT`, `SOLOUA_API_KEY`, and `SOLOUA_MODEL`. The configuration is self-describing:

```sh
soloua -C path     # lookup order and load state
soloua -C schema   # every key, type, default, and environment variable
soloua -C show     # effective values and their sources (API key never printed)
soloua -C init     # commented template (same as config.example)
```

One task can be run without entering the REPL; answers and progress go to stdout, the banner to stderr:

```sh
soloua -p "list every TODO and fix the easy ones" | tee report.txt
soloua -p '!make test'   # run a shell command directly; exit code is the command's
soloua -r -p "continue"  # resume the current .soloua_sess.json first
```

Or use the browser UI: `./soloua-web --root ~/Projects` prints a
`http://127.0.0.1:8787/` URL and an access token; open the URL, enter the token
in the password field, pick a workspace, then resume a saved session or start a
new one. Each open workspace is a pane that keeps
working in parallel. To reach it from elsewhere, keep it on loopback and put an
authenticated reverse proxy in front, naming the proxy URL with
`--public-url https://agent.example`; see [`docs/web.md`](docs/web.md).
`soloua-web` accepts session deep links (`/?workspace=...&session=...`) to
focus or open a specific session; the optional
[`examples/raemote-notify/`](examples/raemote-notify/) plugin pushes a Raemote
notification at turn end whose tap opens that link in the Raemote app.

Non-interactive exit codes: `0` success, `1` request/model failure, `130` Ctrl-C; `!cmd` returns the command's own exit code. Other CLI options: `-c/--config <file>` selects the config file, `-C/--config-info <path|schema|show|init>` inspects configuration, `-h/--help` prints usage and the command list, `-V/--version` prints the version. Positional arguments and unknown flags are errors.

## Configuration

Settings are read from a line-oriented `key = value` file selected by `-c/--config`, else `$SOLOUA_CONFIG`, else `$XDG_CONFIG_HOME/soloua/config`, else `~/.config/soloua/config`. Environment variables override the file. The directory containing the file is the config dir and also holds `AGENTS.md`, `skills/`, `commands/`, `mcp.json`, `plugins/`, `tools.json`, and `history`. The copyable template is [`config.example`](config.example), generated by `soloua -C init`.

| Key | Environment variable | Default |
| --- | --- | --- |
| `endpoint` | `SOLOUA_ENDPOINT` | `https://example.com` (placeholder) |
| `api_key` | `SOLOUA_API_KEY` | unset |
| `model` | `SOLOUA_MODEL` | `model-id` (placeholder) |
| `reasoning_effort` | `SOLOUA_REASON` | `high` |
| `temperature` | `SOLOUA_TEMP` | `0.7` |
| `timeout` | `SOLOUA_TIMEOUT` | `120` |
| `system_prompt` | `SOLOUA_SYSPROMPT` | built-in |
| `tmpdir` | `SOLOUA_TMPDIR` | `$TMPDIR/soloua` or `/tmp/soloua` |
| `user_agent` | `SOLOUA_USER_AGENT` | `soloua/0.1.1` |
| `session_header` | `SOLOUA_SESSION_HEADER` | `x-opencode-session` |
| `context_window` | `SOLOUA_CONTEXT_WINDOW` | `auto` (reads `/models`, fallback `128000`) |
| `reserve_tokens` | `SOLOUA_RESERVE_TOKENS` | `16384` |
| `cut_at` | `SOLOUA_CUT_AT` | `0.9` |
| `shell` | `SOLOUA_SHELL` | automatic |
| `no_color` | `NO_COLOR` | `false` |
| `reasoning_color` | `SOLOUA_REASONING_COLOR` | `2` |
| `tool_color` | `SOLOUA_TOOL_COLOR` | `4` |
| `verbose` | `SOLOUA_VERBOSE` | `false` |
| `stream` | `SOLOUA_STREAM` | `true` |

Additional variables: `SOLOUA_CONFIG` (config file path), `SOLOUA_MCP_CONFIG` (extra MCP config loaded last), `TMPDIR` and `SHELL` (fallbacks). Full semantics, precedence, and session-file interaction are documented in [`docs/config.md`](docs/config.md); the parser and schema table live in [`config.c`](config.c).

The session ID (UUID) is stored in `.soloua_sess.json` and sent as the `session_header` header on provider requests; it is never placed in the request body. Config-file changes apply on restart; REPL commands such as `/model` apply immediately.

## REPL Commands

| Command | Purpose |
| --- | --- |
| `/help`, `/quit` | Usage and command list; exit |
| `/clear`, `/new [name]`, `/resume [id\|name]`, `/fork [name]` | Reset conversation or manage sessions |
| `/export [path]`, `/name [name]`, `/usage` | Export (HTML/MD/JSON), name, and token usage |
| `/model [id]`, `/reasoning [level]`, `/temperature [v]` | Inspect or change model parameters |
| `/verbose [on\|off]` | Toggle detailed vs compact output |
| `/stream [on\|off]` | Toggle SSE streaming vs one JSON response |
| `/endpoint [url]`, `/api_key [key]` | Inspect or change provider endpoint and key (never echoed) |
| `/compact`, `/context` | Deterministic compaction and context budget state |
| `/skills`, `/mcp`, `/plugins [disable\|enable <name>]` | List discovered skills, MCP servers, and hook plugins; toggle a plugin at runtime |
| `/refresh [tools\|mcp\|skills\|plugins]` | Reload runtime registries without restarting |
| `/models`, `/config [path\|schema\|show\|init]` | List endpoint models; config introspection |
| `!command` | Local shell command, bypassing the model |

Responses stream over SSE by default (`stream = true`, requesting `stream_options.include_usage`); content and reasoning print as tokens arrive, tool-call argument deltas are reassembled, and a provider that returns plain JSON is handled transparently. `/stream off`, `stream = false`, or `SOLOUA_STREAM=0` selects a single JSON response. Verbose mode (`/verbose on`, `verbose = true`, or `SOLOUA_VERBOSE=1`) prints full reasoning and detailed tool-call previews. Compact mode (the default; `/verbose off`, `verbose = false`, or `SOLOUA_VERBOSE=0`) replaces detailed previews with two live status lines that refresh in place during streaming: `--- tool use(3): bash, read, edit...` and `--- Reasoning(5k): ...tail...` (reasoning counts characters). Tool use is blue (ANSI 256-color index 4) and reasoning is green (index 2); `tool_color` and `reasoning_color` override the indices, and `no_color` disables all ANSI styling. Each line is clipped to the detected terminal width (or 120 columns when the width is unknown) so it never wraps; tool names keep the leading entries and reasoning keeps the latest text, both ending with `...` when clipped. Counters accumulate across consecutive reasoning and tool rounds, then commit above and reset when user-facing content or a tool error appears. A trailing backslash continues input on the next line. Tab completion covers commands, built-in command arguments, model IDs, and archived session IDs. A leading space bypasses readline history. Accepted REPL input is saved to `history` in the config dir (mode 0600, last 1000 entries) and loaded on the next start. Ctrl-C never terminates the agent: it kills a running command's process group, abandons a pending API request, or clears the current input line.

## Skills

Agent Skills in the `SKILL.md` format are discovered at startup and on `/refresh skills` from config dir `skills/<name>/SKILL.md`, git root and cwd `.agents/skills/` and `.soloua/skills/`. Only name, description, and path are injected into the system prompt; the body is read by the model when relevant. `/skills` lists skills and `/<skill-name> [arguments]` invokes one. Implementation: [`skills.c`](skills.c) and [`session.c`](session.c) (skill discovery and prompt injection); details: [`docs/skills.md`](docs/skills.md).

## MCP

A minimal MCP client supports stdio and Streamable HTTP servers through the standard `mcpServers` JSON format. Configuration is read from config dir `mcp.json`, git root and cwd `.mcp.json` / `.soloua/mcp.json`, and finally the file at `SOLOUA_MCP_CONFIG`; later definitions override same-named servers.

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

Servers are connected at startup and on `/refresh mcp`; each tool is exposed as `mcp__<server>__<tool>` to the model and as `tools.mcp__<server>__<tool>` in codemode. `/mcp` lists servers and tools. Resources, prompts, and server-initiated requests are not implemented. Implementation: [`mcp.c`](mcp.c); details: [`docs/mcp.md`](docs/mcp.md).

## Plugins

Hook plugins are local shared libraries loaded from config dir `plugins/`, git root `.soloua/plugins/`, and cwd `.soloua/plugins/`; later directories override same-named plugins. The fixed C ABI in [`soloua_plugin.h`](soloua_plugin.h) defines four hooks: `user_prompt`, `pre_tool`, `post_tool`, and `turn_end`. Each hook runs in an isolated worker process with a hard timeout; plugins may call Soloua tools synchronously through the `soloua_api` vtable without re-triggering hooks. Failures are reported and ignored by default, or deny `pre_tool` when the plugin advertises `SOLOUA_PLUGIN_FAIL_CLOSED`. `/plugins` lists loaded plugins, hooks, paths, and load errors; `/plugins disable <name>` and `/plugins enable <name>` toggle a plugin at runtime, and `/refresh plugins` rescans and re-probes plugin files (a replaced `.so` takes effect on the next hook call).

```sh
# build and install the turn-end notification examples
cc -shared -fPIC -I. $(pkg-config --cflags json-c) \
   -o bark-notify.so examples/bark-notify/bark-notify.c \
   $(pkg-config --libs json-c) -lcurl
cc -shared -fPIC -I. $(pkg-config --cflags json-c) \
   -o raemote-notify.so examples/raemote-notify/raemote-notify.c \
   $(pkg-config --libs json-c) -lcurl
mkdir -p ~/.config/soloua/plugins
cp bark-notify.so raemote-notify.so ~/.config/soloua/plugins/
```

Implementation: [`plugin.c`](plugin.c) and [`soloua_plugin.h`](soloua_plugin.h); ABI, event schemas, and failure rules: [`docs/plugins.md`](docs/plugins.md); examples: [`examples/bark-notify/`](examples/bark-notify/) and [`examples/raemote-notify/`](examples/raemote-notify/).

## Tools and Codemode

The model directly calls ten built-in tools (`read`, `write`, `edit`, `find`, `grep`, `ls`, `bash`, `define_tool`, `codemode`, `subagent`) plus any custom and MCP tools; after a context cut, `recall` becomes available. Codemode scripts can call every tool except `codemode` and `subagent`. Tool definitions and execution are in [`tools.c`](tools.c). Reads, command output and provider responses have size caps (regular files only, 8 MiB of command output, 64 MiB per provider response) so a runaway source fails instead of exhausting memory.

`subagent` runs one forked agent turn in a fresh context and pinned session. Blocking runs stream progress as nested events (`"sub"` field) and return the final reply plus `session: <id>`; `background: true` returns the handle at once and `wait`/`list`/`cancel` manage running jobs (timeouts and Ctrl-C never kill them), with private MCP servers per child so concurrent subagents stay isolated. Pass that id back as `session` to continue iterating; `model` and `tools` narrow the run (`tools` per call, never granting `subagent` itself). See [`docs/subagent.md`](docs/subagent.md); implementation in [`subagent.c`](subagent.c).

```lua
-- codemode: filter inside the sandbox; only the return value reaches the model
local txt = tools.read({path = "src/main.c"})
local lines = {}
for line in txt:gmatch("[^\n]+") do
  if line:find("TODO") then lines[#lines + 1] = line end
end
return {count = #lines, lines = lines}
```

`codemode` takes raw Lua 5.1 (LuaJIT) source and runs it in a forked worker with JIT enabled, a 256MB memory limit, output truncation, optional first-line `-- @options: {"max_output_tokens": 10000, "timeout_ms": 60000}`, and store writes committed only on success. Globals include `tools.*`, `text()`, `return`, `print`/`console.*`, `exit()`, `store()`/`load()`, `api()`, `ALL_TOOLS`, `searchTools()`, `describeTool()`, and `describeNamespace()`. The full contract is in [`docs/codemode.md`](docs/codemode.md); the sandbox and tool bridge are in [`codemode.c`](codemode.c).

`define_tool` saves custom LuaJIT tools to `.soloua/tools.json` at the git root (`scope: "project"`, default) or the config dir's `tools.json` (`scope: "global"`). Layers are merged config dir < git root < cwd; definitions are never sent to the provider and are not stored in session files. The registry and merge logic are in [`tools.c`](tools.c); the script runtime is [`codemode.c`](codemode.c); refer to [`docs/codemode.md`](docs/codemode.md#custom-tools).

## Sessions

`.soloua_sess.json` in the working directory holds the current session: session ID, name, model parameters, full message history, token usage, compaction state, codemode store, and tool schema. Each session is mirrored to `.soloua_sessions/<session_id>.json` for `/resume` and `/fork`. Startup always begins a fresh session; `-r/--resume` or `/resume` restores one explicitly and prints the last user prompt and assistant response. The files contain the full conversation and may include secrets: they are created with owner-only permissions (0600, `.soloua_sessions` 0700) and are excluded by `.gitignore`; they must not be committed, and two Soloua CLI engines should not run concurrently in the same directory.

## Tests and Troubleshooting

`make test` runs `tests/soloua_tests.py` against a local mock OpenAI endpoint, covering provider schema, REPL commands, sessions, tools, custom tools, codemode, subagent, compaction and recall, Skills, plugins, and MCP. No network or API key is required. `make coverage` includes fork children via gcov dumps and enforces aggregate floors of 90% line and 64% branch coverage.

| Symptom | Cause / fix |
| --- | --- |
| Missing headers or `pkg-config` lookup failure | Install the libcurl / json-c / readline / LuaJIT development packages |
| `Illegal instruction` | Built with `--enable-native` (or `-march=native`) on a different CPU; rerun `./configure` without it and `make` |
| Request failure | Inspect the printed `--- provider error: <METHOD> <URL> -> ...` line; verify endpoint (including any `/v1` prefix), API key, and model, or use `/models` |
| Repeated bash timeouts | Raise `SOLOUA_TIMEOUT` or run long jobs in the background with `nohup ... &` |
| codemode timeout or memory error | Adjust `timeout_ms` / `max_output_tokens` via `-- @options`, or aggregate results inside the script; the hard limit is 256MB per script |
| Stale session state | State is held in `.soloua_sess.json`; use `/clear`, `/new`, or `/resume` |

## Credits

- [Solo-C](https://github.com/luxferre/solo-c) (Luxferre, public domain): design source for single-file coding agent, readline REPL, fork+curl provider shim, sessions, and Ctrl-C handling.
- [pi](https://github.com/earendil-works/pi) (earendil-works): codemode tool bridge, options line, output format, discovery API, store, and limits philosophy.
- [LuaJIT](https://luajit.org/) (Mike Pall): embedded Lua runtime.

## License

Soloua is licensed under the GNU Lesser General Public License v3.0 or later (LGPL-3.0-or-later). See [`LICENSE`](LICENSE) for the LGPLv3 terms and [`COPYING`](COPYING) for the GNU GPLv3 terms they supplement. Programs can link `libsoloua` under the LGPL without adopting the LGPL themselves; modifications to the library stay under the LGPL.
