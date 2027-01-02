# Plugins and hooks

Soloua plugins are local shared libraries that intercept the agent loop. They
exist for the places where MCP tools, Agent Skills, and bash cannot reach:
before a model prompt is sent, before and after every tool call, and when a
turn finishes. A plugin does not add tools or slash commands; a tool it wants
to provide can be exposed through MCP, `define_tool`, or a shell command.

The ABI is defined in [`soloua_plugin.h`](../soloua_plugin.h). It is deliberately
small: fixed exported hook symbols, JSON context and decision strings, and a
vtable with `call_tool` and `set_result`.

## Discovery

Soloua scans for plugin shared libraries at startup, in this order:

1. Config dir `plugins/*.so` (`~/.config/soloua/plugins/` by default).
2. Git root `.soloua/plugins/*.so` (when the cwd is inside a git repository and
   differs from the git root).
3. Current working directory `.soloua/plugins/*.so`.

On macOS `.dylib` is also accepted. The plugin name is the file name without
the extension; it must contain only letters, digits, `_`, `-`, and `.`.
Same-named plugins from a later directory replace earlier ones, so project
plugins override user plugins. Plugins are discovered at startup and on
`/refresh plugins`, which rescans the directories and re-probes every plugin.
Because every hook runs in a fresh worker that `dlopen`s the current file
down the recorded path, replacing a `.so` and running `/refresh plugins`
picks up the new code and metadata without restarting Soloua.

Each plugin is probed in a short-lived worker process before hooks are enabled.
Probe failures print `soloua: plugin "<name>": <reason>` to stderr and skip
that plugin; other plugins and Soloua still start. `/plugins` lists loaded
plugins, their hooks, description, source path, flags, and load errors.

`/plugins disable <name>` and `/plugins enable <name>` toggle a plugin at
runtime (matched by file name or descriptor display name); `/plugins` marks
disabled plugins with `disabled`. Disabled plugins keep their metadata but
none of their hooks run, so a disabled fail-closed plugin cannot deny tool
calls. The disabled set lives in memory: it survives `/refresh plugins`
(matched by plugin name) and `/clear`, and is reset on restart.

## Example

```c
#include "soloua_plugin.h"
#include <string.h>

const soloua_plugin_desc soloua_plugin = {
  SOLOUA_PLUGIN_ABI, sizeof(soloua_plugin_desc),
  "guard", "deny obviously dangerous shell commands",
  SOLOUA_PLUGIN_FAIL_CLOSED, 2000
};

int soloua_hook_pre_tool(const soloua_api *api, const char *ctx_json) {
  if(strstr(ctx_json, "\"tool\":\"bash\"") &&
     strstr(ctx_json, "rm -rf /")) {
    api->set_result(api->ctx, "{\"deny\":\"refusing recursive removal of /\"}");
  }
  return 0;
}
```

Build it into a plugin directory:

```sh
mkdir -p .soloua/plugins
cc -shared -fPIC -I/path/to/soloua -o .soloua/plugins/guard.so guard.c
```

On macOS use `-dynamiclib -fPIC` (the output may also use `.dylib`). Plugins do
not link against Soloua; the `soloua_api` vtable is passed in.

Complete turn-end push notifiers (using libcurl and json-c) live in
[`examples/bark-notify`](../examples/bark-notify/) and
[`examples/raemote-notify`](../examples/raemote-notify/); the Raemote example
also deep-links the active workspace and session back into `soloua-web`.

## ABI

Include `soloua_plugin.h`. A plugin exports any subset of four fixed hook
symbols:

```c
int soloua_hook_user_prompt(const soloua_api *api, const char *ctx_json);
int soloua_hook_pre_tool(const soloua_api *api, const char *ctx_json);
int soloua_hook_post_tool(const soloua_api *api, const char *ctx_json);
int soloua_hook_turn_end(const soloua_api *api, const char *ctx_json);
```

Each hook returns `0` on success or nonzero on error. Hooks report a decision
by calling `api->set_result(api->ctx, decision_json)`. Not calling it (or
passing `NULL`) means "no change". The host copies the string immediately, so
the plugin keeps ownership.

The optional exported descriptor supplies metadata:

```c
typedef struct soloua_plugin_desc {
  uint32_t abi_version; /* SOLOUA_PLUGIN_ABI */
  uint32_t size;        /* sizeof(soloua_plugin_desc) */
  const char *name;     /* optional display name; defaults to the file name */
  const char *description;
  uint32_t flags;       /* SOLOUA_PLUGIN_FAIL_CLOSED */
  uint32_t timeout_ms;  /* per hook deadline; 0 means the default (10000) */
} soloua_plugin_desc;

const soloua_plugin_desc soloua_plugin = { ... };
```

The symbol is optional; without it the plugin uses the file name, fail-open
behavior, and the default timeout. Struct fields are only ever appended;
`abi_version` and `size` gate compatibility.

`api->call_tool(api->ctx, name, args_json)` synchronously calls a Soloua tool.
`args_json` must be a JSON object string. The returned borrowed pointer is a
JSON result envelope:

```json
{
  "text": "model-facing text",
  "is_error": false,
  "structured": { "output": "...", "exit_code": 0 }
}
```

`structured` is optional (present for `bash`). The pointer is valid until the
next `call_tool` call or until the hook returns. `NULL` means a host/IPC
failure. Tool errors are returned as `is_error: true`, not `NULL`.

Tool calls made by a hook, and any nested tool calls those calls cause, do not
trigger pre/post tool hooks. Images and other attachments are not exposed to
hooks and pass through unchanged.

## Isolation and execution

Each hook invocation runs in a fresh worker process spawned by `posix_spawn`
from the Soloua binary itself (`--plugin-worker`). The worker `dlopen`s the
plugin, passes a vtable whose `call_tool` forwards JSON lines over a
`socketpair` to the parent, calls the hook, and exits with `_exit` so plugin
destructors cannot hang it.

Consequences:

- A plugin crash, `exit()`, or infinite loop cannot crash or hang Soloua; the
  parent reports a diagnostic and applies the failure policy.
- Plugin global state does not survive between hook invocations. Use files for
  persistent state. There is no plugin store or `load`/`store` API.
- Hook stdout/stderr are inherited from the terminal for debugging; stdin is
  `/dev/null`. The RPC channel uses a separate socket fd.
- The per-hook deadline is the descriptor's `timeout_ms` (default 10000 ms),
  further bounded by an outer codemode script deadline when applicable. On
  expiry or Ctrl-C the parent kills and reaps the worker.
- Incoming context/decision messages are capped at 32 MiB.

Hook plugins are trusted local code with the user's permissions. They can call
tools (including `bash`) and use their language runtime freely. The worker
isolates crashes and hangs, not malice. Review `.soloua/plugins` in untrusted
repositories before starting Soloua.

## Events

Common context fields for every event:

```json
{
  "event": "pre_tool",
  "session_id": "...",
  "cwd": "/absolute/working/directory"
}
```

`session_id` is omitted before a session exists.

### `user_prompt`

Runs once when a user task is about to be sent to the model: `-p/--prompt`,
REPL input, markdown slash commands, and skill commands all pass through it.

Context:

```json
{ "event": "user_prompt", "prompt": "original text", ... }
```

Decision (optional): `{"prompt": "replacement text"}`. The replacement is
persisted in the session as the user message. Hooks run in plugin-name order;
each hook sees the previous replacement.

### `pre_tool`

Runs before every dispatched tool call, including codemode's nested `tools.*`
calls and MCP/custom tools. It does not run for the user's direct `!cmd` shell
commands or for tool calls made from inside a hook.

Context:

```json
{
  "event": "pre_tool",
  "tool": "bash",
  "args": { "command": "echo hi" },
  "nested": false,
  ...
}
```

`nested` is `true` for calls made from codemode or another tool bridge.

Decision (optional): `{"deny": "reason"}`. Denial short-circuits the chain and
returns a tool error `denied by plugin "<name>": <reason>` without executing the
tool. An empty or missing reason becomes `denied by plugin "<name>"`. `pre_tool`
cannot rewrite arguments in ABI v1. A hook that returns an object with any
other field is treated as invalid.

### `post_tool`

Runs after a dispatched tool call finishes, including failed tools, unless the
call was denied by `pre_tool`. It covers direct and nested calls.

Context result uses the same shape as `call_tool`:

```json
{
  "event": "post_tool",
  "tool": "bash",
  "args": { "command": "..." },
  "nested": false,
  "result": {
    "text": "model-facing text",
    "is_error": false,
    "structured": { "output": "...", "exit_code": 0 }
  },
  ...
}
```

Decision (optional): `{"result": { ... }}`. Fields:

- `text`: replacement text; omitted keeps the previous text.
- `is_error`: boolean; omitted keeps the previous error flag.
- `structured`: replacement structured value (any JSON value; `null` removes
  it). If `structured` is omitted, the old structured value is dropped. This
  prevents a redaction hook from leaving an unredacted `structured` result for
  codemode to read while rewriting only `text`.

Hooks run in plugin-name order and each sees the previous hook's result.

### `turn_end`

Runs after a turn finishes (normal completion, provider error, or Ctrl-C).
Return values are ignored.

Context:

```json
{
  "event": "turn_end",
  "status": "ok",
  "duration_ms": 12345,
  "subagent": false,
  "reply": "final assistant text...",
  "session_name": "...",
  "session_id": "...",
  "cwd": "..."
}
```

`status` is `ok`, `error`, or `interrupted`. `duration_ms` is the wall-clock
duration of the turn in milliseconds. `subagent` is `true` when the turn ran
inside a `subagent` child and `false` for the main agent's own turns; plugins
that only care about the main agent can ignore `subagent: true` events.
`reply` is the last non-empty assistant content in the turn, capped at 4096
bytes followed by `...[truncated]`. `session_name` is omitted if the session
has no name.

## Failure policy

- Default (`flags` without `SOLOUA_PLUGIN_FAIL_CLOSED`): a hook that crashes,
  times out, exits unexpectedly, returns nonzero, or produces an invalid
  decision prints a diagnostic and is ignored; the agent continues.
- With `SOLOUA_PLUGIN_FAIL_CLOSED`: the same failures for `pre_tool` deny the
  tool with `denied by plugin "<name>": <error>`.
- Probe/load failures still skip the plugin; the host cannot read a descriptor
  from a library that will not load.

## macOS notes

- `dlopen`/`dlsym` live in libSystem; `-ldl` is only added on non-Darwin.
- Hook workers are spawned with `posix_spawn` from the current executable
  (`_NSGetExecutablePath` on macOS, `/proc/self/exe` on Linux), avoiding
  bare-`fork` dyld/lock hazards.
- Plugins use native C ABI and do not resolve host symbols, so neither
  `-rdynamic` nor `-undefined dynamic_lookup` is needed.
- A Soloua binary signed with the hardened runtime and library validation
  enabled cannot load unsigned third-party plugins unless it carries the
  `com.apple.security.cs.disable-library-validation` entitlement.

## Limits and non-goals

- No LuaJIT/Python/JavaScript loader is built in; plugins are compiled shared
  libraries. A LuaJIT user can build a thin shim embedding LuaJIT and exporting
  the hook symbols.
- No plugin-defined tools, commands, or system prompt snippets in ABI v1.
- No hooks for `ask`/interactive approvals, argument rewriting, session
  compaction, or provider requests.
- No persistent worker, plugin store, or dependency management; runtime
  enable/disable is in-memory only, with no config file toggle.
