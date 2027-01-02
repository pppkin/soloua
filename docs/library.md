# libsoloua: engine library interface

License: LGPL-3.0-or-later (`LICENSE` plus `COPYING` for the GPLv3 terms it
supplements). A front end can link the shared library under the LGPL without
being LGPL itself, as long as users can replace the library; changes to the
library stay under the LGPL.

Soloua is split into an engine library (`libsoloua.so` / `libsoloua.a` on
Linux; `libsoloua.<version>.dylib` / `libsoloua.a` on macOS, with
`libsoloua.h`, and `engine.c`, `config.c`, `provider.c`, `session.c`,
`skills.c`, `agent.c`, `ops.c` behind the internal `engine.h`) and a CLI front
end (`main.c`). The CLI includes only `libsoloua.h` and links the shared
library dynamically; other terminal, web, or native front ends can link the
same library and drive the same engine; `soloua-web` (`web.c`, `worker.c`,
see [`docs/web.md`](web.md)) is the browser front end.

## Linking

```sh
./autogen.sh && ./configure   # once from a source checkout; generates Makefile and config.h
make                          # builds libsoloua.so.0.1.1 (+ symlinks), libsoloua.a, and the soloua CLI
cc myfront.c -I. -L. -lsoloua -Wl,-rpath,"$PWD" \
   $(pkg-config --libs libcurl json-c luajit) -lm -ldl
# or statically:
cc myfront.c -I. libsoloua.a $(pkg-config --libs libcurl json-c luajit) -lm -ldl
```

- The shared library carries `SONAME libsoloua.so.0`; `libsoloua.so.0.1.1`
  is the real file and `libsoloua.so.0` / `libsoloua.so` are symlinks.
  On macOS the install name is `@rpath/libsoloua.0.dylib` and the real file
  is `libsoloua.0.1.1.dylib`, symlinked from `libsoloua.0.dylib` /
  `libsoloua.dylib`; linking needs no `-ldl`.
- The CLI is linked with `-lsoloua` and run path `$ORIGIN:$ORIGIN/../lib`
  (`@loader_path` / `@loader_path/../lib` on macOS), so in-tree runs find
  the library next to the binary and installed runs find it in
  `<prefix>/lib`.
- `make install` installs the binary to `--bindir` (default `$(prefix)/bin`),
  the libraries to `--libdir` (default `$(prefix)/lib`), and `libsoloua.h` to
  `--includedir` (default `$(prefix)/include`); `BINDIR`, `LIBDIR`, `INCDIR`,
  and `DESTDIR` may also be passed to `make install`. The run path makes the
  CLI work from any prefix; `./configure --prefix=/usr` installs
  `/usr/bin/soloua` and `/usr/lib/libsoloua.so.0` on Linux (the dylib
  equivalents on macOS). Other front ends need their own run path or the
  library in a loader-visible directory.
- Only the public functions below are exported (`-fvisibility=hidden`);
  internal module symbols are not visible to the host process and cannot
  collide with or be interposed by host symbols.
- Front-end dependencies (`readline`) are not used by the library; a front
  end needs only `libsoloua.h` plus its C libraries.

The engine never writes to stdout, never installs signal handlers, and never
calls `exit`. Config-file warnings, plugin diagnostics, and MCP startup
errors are still written to stderr.

### ABI

`SOLOUA_ABI_VERSION` and the SONAME major (`libsoloua.so.0`) change together
when the C ABI breaks. `soloua_options` starts with `size =
sizeof(soloua_options)` so new fields can be appended compatibly; an engine
rejects an options struct smaller than it knows. The `status` operation
reports `version` and `abi`. Events and operations are JSON strings: adding
fields or event types is compatible, and front ends should ignore event
types they do not know.

## API

```c
typedef struct soloua_ctx soloua_ctx;
typedef void (*soloua_event_fn)(void *ud, const char *ev_json);

typedef struct {
  size_t size;              /* sizeof(soloua_options) */
  const char *config_file;  /* -c/--config, NULL for the default lookup */
  const char *workspace;    /* session/prompt workspace, NULL for cwd */
  void *ud;
  soloua_event_fn on_event;
} soloua_options;

soloua_ctx *soloua_open(const soloua_options *opt, char **err);
int soloua_start(soloua_ctx *ctx, int resume);
int soloua_attach(soloua_ctx *ctx, const char *session_id);
void soloua_close(soloua_ctx *ctx);
int soloua_send(soloua_ctx *ctx, const char *text);
int soloua_send_images(soloua_ctx *ctx, const char *text, const char *images_json);
void soloua_cancel(soloua_ctx *ctx);
char *soloua_op(soloua_ctx *ctx, const char *op, const char *args_json);
char *soloua_sessions(const char *workspace);
void soloua_free(void *p);
int soloua_plugin_worker(int argc, char **argv);
```

All public functions are marked `SOLOUA_API` (default symbol visibility).

- `soloua_open` loads configuration (`defaults < file < environment`) and
  resolves paths. It starts no registries, plugins, MCP servers, or
  sessions, so config-only front ends can call `soloua_op(ctx, "config",
  ...)`. `*err` is a malloc'd message when NULL is returned.
- `soloua_start(ctx, resume)` loads skills, custom commands, MCP, and
  plugins, then creates a fresh session or resumes the current session
  file. Returns `0` ok, `1` when resuming but no session file exists, `2`
  when the file cannot be resumed.
- `soloua_attach(ctx, session_id)` loads the same registries and attaches
  `.soloua_sessions/<session_id>.json`; an empty or NULL `session_id` starts a
  fresh session. The context stays pinned: saves go only to that session file
  and `.soloua_sess.json` (the current-session pointer) is never read or
  written, so several processes can drive sessions of one workspace in
  parallel. Returns `0` ok, `1` when the session file is missing, `2` when it
  cannot be loaded. Tools and shell commands run in the process working
  directory, so `chdir()` to the workspace before opening the context when the
  two differ; session paths and the prompt's workspace block still come from
  the `workspace` option.
- `soloua_send` runs one full user turn synchronously (provider request,
  streaming, tool calls, compaction, session saves) and returns `0` ok,
  `1` error, `130` interrupted. Events fire on the calling thread.
- `soloua_send_images` is `soloua_send` with images attached to the user
  message. `images_json` is a JSON array of `{"mime_type":"image/...",
  "data":"<base64>"}` (at most 8 valid entries are kept). They are stored on
  the user message in the session and sent to the provider as OpenAI-style
  `image_url` content parts alongside the text.
- `soloua_cancel` sets the cancel flag read by a running turn or operation. It
  is safe from a signal handler or another thread. Each `soloua_send` and
  `soloua_op` call starts with the flag cleared.
- `soloua_op` runs a command-style operation and returns a malloc'd JSON
  object string (free with `soloua_free`). It never prints. Unknown ops
  return `{"error":"unknown op"}`.
- `soloua_sessions(workspace)` lists the conversations under
  `<workspace>/.soloua_sessions` as `{"sessions":[...]}`, the same rows as
  `soloua_op(ctx, "resume", NULL)`. It needs no context, so a front end can
  show the session picker while a turn occupies the engine.
- `soloua_plugin_worker` handles the `argv[0] --plugin-worker ...`
  re-execution that plugin hooks use; call it first in `main()` and exit
  with its return value.

One context is active at a time: internal modules (tools, codemode, tuck,
mcp, plugin) reach the current context through an internal pointer. A front
end should call the API from one thread; `soloua_cancel` is the only call
allowed from another.

## Events

Each event is a JSON object string with a `type`:

| type | fields | when |
| --- | --- | --- |
| `request` | | before each provider request |
| `stream_start` | | response headers show SSE streaming |
| `response_ready` | `live` | response received (non-live bodies follow) |
| `reasoning` | `text` | reasoning delta (or full text when not live) |
| `reasoning_end` | | reasoning finished for this response |
| `text_delta` | `text` | streamed assistant content delta |
| `text_end` | | streamed content finished |
| `text` | `text` | complete assistant content when not live |
| `tool_start` | `name`, `args`, `id` | before a tool executes |
| `tool_end` | `name`, `is_error`, `output`, `id` | after a tool executes |
| `notice` | `text` | user-facing engine notice (interrupted, dead rounds) |
| `provider_error` | `method`, `path`, `endpoint`, `message`, `body` | failed provider call |
| `context_compacted` | `before`, `after`, `kept_from` | compaction ran |
| `turn_end` | `status`, `model`, `duration`, `requests`, `prompt_tokens`, `completion_tokens`, `total_tokens`, `reply` | end of every turn |

Events of a blocking `subagent` run are the display events above (`text`,
`text_delta`, `text_end`, `reasoning`, `reasoning_end`, `tool_start`,
`tool_end`, `notice`, `provider_error`, `context_compacted`) with an extra
`sub` field holding the parent tool call id. Lifecycle events (`request`,
`response_ready`, `stream_start`, `turn_end`) are never nested: they always
describe the top-level turn. Background subagent jobs (`background: true`)
forward no nested events; their reply is returned when collected with `wait`.

Engine events carry model/semantic data; rendering (colors, compact status
lines, verbose blocks, truncation for display) belongs to the front end.

## Operations

`args_json` is a JSON object string or NULL.

| op | args | result |
| --- | --- | --- |
| `status` | | endpoint, model, reasoning, temperature, stream, verbose, no_color, reasoning_color, tool_color, timeout, session_file, workspace, config_dir, session_id, session_name, version, abi |
| `config` | `action`: show/path/schema/init | `text` (preformatted report) |
| `new` | `name`? | `ok` |
| `clear` | | `ok` |
| `resume` | `id`? | `sessions` array (rows carry `parent_session` for subagent sessions), or `resumed` |
| `session_info` | | session_id, name, last_user, last_assistant |
| `state` | | snapshot used by `soloua-web`: status, context, transcript |
| `transcript` | | messages (role, content, reasoning, tool_calls, tool_call_id, images count; no system prompt, no image payloads), compaction (`first_kept_index`, `tokens_before`) when present |
| `fork` | `name`? | session_id |
| `export` | `path`? | ok, path |
| `usage` | | counters, or `none` |
| `skills` | | skills array |
| `commands` | | custom commands array |
| `expand` | `line` ("name args") | prompt, or `unknown` |
| `mcp` | | servers array |
| `plugins` | none, or `action` enable/disable + `name` | plugins array, or ok/name/enabled, or error |
| `refresh` | `what`: all/tools/mcp/skills/plugins | counts per refreshed registry |
| `compact` | | compacted |
| `context` | | window, source, reserve_tokens, cut_at, estimated, band, room, compaction (omitted when there is none) |
| `models` | | models array (provider errors arrive as events) |
| `model` | `set`? | model |
| `reasoning` | `set`? | reasoning |
| `verbose` | `set`? | verbose, or error |
| `stream` | `set`? | stream, or error |
| `temperature` | `set`? | temperature, or error |
| `name` | `set`? | name |
| `api_key` | `set`? or clear | set, length |
| `endpoint` | `set`? | endpoint |
| `shell` | `command` | output, exit_code, timed_out, interrupted, output_limited, timeout |
| `model_ids` | `refresh`? | cached models array (completion; fetched lazily) |
| `session_ids` | | session file ids (completion) |

`config` returns preformatted text because `-C show/path/schema/init` is the
engine's own documentation; the other report-style ops return structured
data and the CLI formats them.
