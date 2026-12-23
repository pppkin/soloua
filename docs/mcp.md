# MCP in Soloua

Soloua includes a minimal MCP **stdio** client. Configured servers are spawned at startup, their tools are added to the model tool list, and each tool is also callable from codemode as `tools.mcp__<server>__<tool>`.

## Configuration

Soloua reads the standard `mcpServers` JSON format (it also accepts `mcp_servers` as the top-level object):

```json
{
  "mcpServers": {
    "files": {
      "command": "npx",
      "args": ["-y", "@modelcontextprotocol/server-filesystem", "/path/to/notes"],
      "env": {"SOME_VAR": "value"}
    }
  }
}
```

Each server needs a non-empty `command`; `args` is an array (a single string is also accepted); `env` is an object whose values are applied to the child process environment (initial values are strings, other JSON values are serialized as compact JSON). The child inherits the parent environment and then applies `env` entries. Other fields such as `url` are ignored.

A JSON file whose root is not an object prints `soloua: <path>: invalid MCP config`; servers without a usable `command` are skipped. Missing config files are silently skipped.

## Where configs are read from

At startup Soloua loads, in this order:

1. Config dir `mcp.json` (`~/.config/soloua/mcp.json` by default; see [docs/config.md](config.md)).
2. Git repository root `.mcp.json` and `.soloua/mcp.json` (when the cwd is inside a git repository).
3. Current working directory `.mcp.json` and `.soloua/mcp.json`.
4. The file named by `SOLOUA_MCP_CONFIG`, if set (loaded last).

Same-named servers are merged by replacing the earlier definition with the later one. That makes this naturally per-project: put `.soloua/mcp.json` (or `.mcp.json`) in a project's root and those servers exist only when you start `soloua` from inside that project or its subdirectories. Project definitions can also override a same-named global server. The git-root lookup finds the project from a subdirectory; the cwd lookup finds it from the exact directory you start in.

Configs are loaded once at startup; restart `soloua` after changing them.

## Startup and lifecycle

For each configured server Soloua forks a child in its own process group, connects stdin/stdout via pipes, sends `initialize` (`protocolVersion: "2025-06-18"`, client name `soloua`), sends `notifications/initialized`, then calls `tools/list` (following `nextCursor`, up to 100 pages). Server stderr is inherited from the terminal.

- `initialize` and `tools/list` have a 15-second timeout each.
- Failure prints `soloua: mcp server "<name>": <reason>` and marks that server failed; other servers and Soloua still start.
- A failed server is not restarted during the same process. At shutdown, servers are sent `SIGTERM`, then `SIGKILL` if needed.
- Tool discovery happens once at startup; dynamic tool-list changes are not reloaded.

## Exposed tools

Each MCP tool is exposed under a sanitized name:

```text
mcp__<server>__<tool>
```

Characters outside letters/digits/underscore become `_`, and overly long server/tool names are truncated. The server's `inputSchema` object is copied into the model tool schema (if it is not an object, an empty `{"type":"object","properties":{}}` object is used). Tool descriptions are forwarded as-is.

- The model can call `mcp__<server>__<tool>` directly. Slash `/mcp` lists configured servers, commands, tool counts, failures, and each exposed-to-original tool name mapping.
- Codemode scripts can call `tools.mcp__<server>__<tool>(args)`.
- MCP tools appear in `ALL_TOOLS` and discovery APIs, while `describeNamespace()` still returns `nil` (there is no namespace object).
- Name sanitization can theoretically collide; if two servers/tools map to the same name, avoid ambiguous names.

When `tools/call` runs, the original MCP tool name and arguments are sent. Tool calls use the configured `timeout` (`SOLOUA_TIMEOUT`, default 120 seconds; 600 seconds when timeout is disabled with `<= 0`). Results are flattened for the model:

- `text` content items are joined with newlines.
- `image` content becomes `[image content omitted: <mime>]`.
- Other content items become compact JSON text.
- If there are no content items, `structuredContent` (or the raw result) is serialized as JSON; an empty result becomes `(no output)`.
- `isError: true` marks the tool result as an error; protocol errors are reported as `MCP error (<server>/<tool>): <message>`.

## Limitations

- Transport is stdio only (newline-delimited JSON-RPC); HTTP/SSE/WebSocket servers are not supported.
- Only MCP tools are consumed. Resources, prompts, completions, roots, sampling, and server-initiated requests are not implemented; unknown server requests get JSON-RPC error `-32601`.
- Servers are started eagerly at startup, all of them. A slow or failing server delays startup only up to its initialize/list timeout.

## Safety

Starting Soloua runs the configured MCP commands with your user permissions. Review `.soloua/mcp.json` / `.mcp.json` in an untrusted repository before starting Soloua inside it, and do not commit secrets such as API keys in `env`; use your own environment or local untracked config instead.
