# MCP in Soloua

Soloua includes a minimal MCP client with two transports: **stdio** and
**Streamable HTTP**. Configured servers are connected at startup and on
`/refresh mcp`, their tools are added to the model tool list, and each tool is
also callable from codemode as `tools.mcp__<server>__<tool>`.

## Configuration

Soloua reads the standard `mcpServers` JSON format (it also accepts
`mcp_servers` as the top-level object). A server needs either a non-empty
`command` (stdio) or a non-empty `url` (Streamable HTTP); if both are present
`url` wins. Other fields such as `timeout`, `description`, or `exposure` are
ignored.

STDIO:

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

- `args` is an array (a single string is also accepted); non-string items are
  serialized as compact JSON.
- `env` is an object whose values are applied to the child process environment
  (string values as-is, other JSON values serialized as compact JSON). The
  child inherits the parent environment and then applies `env` entries.

STREAMABLE HTTP:

```json
{
  "mcpServers": {
    "gateway": {
      "url": "http://127.0.0.1:8080/mcp",
      "headers": {"Authorization": "Bearer token"}
    }
  }
}
```

- `url` is the MCP endpoint; every JSON-RPC message is sent as an HTTP `POST`.
- `headers` is an object of extra request headers (`Name: value`); string
  values are sent as-is and non-string values are serialized as compact JSON.
- `Accept: application/json, text/event-stream` and
  `MCP-Protocol-Version: 2025-06-18` are always sent. A `Mcp-Session-Id`
  response header captured from `initialize` is echoed on later requests.

A JSON file whose root is not an object prints `soloua: <path>: invalid MCP config`;
servers without a usable `command` or `url` are skipped. Missing config files
are silently skipped.

## Where configs are read from

At startup Soloua loads, in this order:

1. Config dir `mcp.json` (`~/.config/soloua/mcp.json` by default; see [docs/config.md](config.md)).
2. Git repository root `.mcp.json` and `.soloua/mcp.json` (when the cwd is inside a git repository).
3. Current working directory `.mcp.json` and `.soloua/mcp.json`.
4. The file named by `SOLOUA_MCP_CONFIG`, if set (loaded last).

Same-named servers are merged by replacing the earlier definition with the later one. That makes this naturally per-project: put `.soloua/mcp.json` (or `.mcp.json`) in a project's root and those servers exist only when you start `soloua` from inside that project or its subdirectories. Project definitions can also override a same-named global server. The git-root lookup finds the project from a subdirectory; the cwd lookup finds it from the exact directory you start in.

Configs are loaded at startup and again on `/refresh mcp`, which stops and restarts the configured servers; no restart of Soloua is required.

## Startup and lifecycle

For each stdio server Soloua forks a child in its own process group, connects stdin/stdout via pipes, sends `initialize` (`protocolVersion: "2025-06-18"`, client name `soloua`), sends `notifications/initialized`, then calls `tools/list` (following `nextCursor`, up to 100 pages). Server stderr is inherited from the terminal.

For each HTTP server Soloua POSTs the same `initialize` request, keeps any
`Mcp-Session-Id` from the response headers, POSTs `notifications/initialized`
(expecting 202/2xx), then calls `tools/list` the same way. Responses may be
plain `application/json` or a `text/event-stream` body; the JSON-RPC response
whose `id` matches the request is used. Tool calls are POSTed with the
configured `SOLOUA_TIMEOUT` (default 120 seconds; 600 seconds when timeout is
disabled with `<= 0`).

- `initialize` and `tools/list` have a 15-second timeout each.
- Non-2xx HTTP statuses, transport errors, timeouts, and malformed or
  mismatched responses are reported as server failures.
- Failure prints `soloua: mcp server "<name>": <reason>` and marks that server failed; other servers and Soloua still start.
- A failed server is not retried automatically; `/refresh mcp` reloads all configs and retries every server. At shutdown, stdio servers are sent `SIGTERM`, then `SIGKILL` if needed; HTTP servers have no persistent process.
- Tool discovery happens at startup and on `/refresh mcp`; dynamic tool-list changes within a running server require `/refresh mcp`.

## Exposed tools

Each MCP tool is exposed under a sanitized name:

```text
mcp__<server>__<tool>
```

Characters outside letters/digits/underscore become `_`, and overly long server/tool names are truncated. The server's `inputSchema` object is copied into the model tool schema (if it is not an object, an empty `{"type":"object","properties":{}}` object is used). Tool descriptions are forwarded as-is.

- The model can call `mcp__<server>__<tool>` directly. Slash `/mcp` lists configured servers, commands/URLs, tool counts, failures, and each exposed-to-original tool name mapping.
- Codemode scripts can call `tools.mcp__<server>__<tool>(args)`.
- MCP tools appear in `ALL_TOOLS` and discovery APIs, while `describeNamespace()` still returns `nil` (there is no namespace object).
- Name sanitization can theoretically collide; if two servers/tools map to the same name, avoid ambiguous names.

When `tools/call` runs, the original MCP tool name and arguments are sent. Results are flattened for the model:

- `text` content items are joined with newlines.
- `image` content becomes `[image content omitted: <mime>]`.
- Other content items become compact JSON text.
- If there are no content items, `structuredContent` (or the raw result) is serialized as JSON; an empty result becomes `(no output)`.
- `isError: true` marks the tool result as an error; protocol errors are reported as `MCP error (<server>/<tool>): <message>`.

## Limitations

- Stdio is newline-delimited JSON-RPC. HTTP is Streamable HTTP request/response
  only: one `POST` per message, accepting JSON or SSE response bodies; no
  standalone `GET` SSE stream and no server-initiated notifications.
- Only MCP tools are consumed. Resources, prompts, completions, roots,
  sampling, and server-initiated requests are not implemented; unknown server
  requests get JSON-RPC error `-32601`.
- Servers are started eagerly at startup, all of them. A slow or failing server delays startup only up to its initialize/list timeout.

## Safety

Starting Soloua runs the configured stdio MCP commands with your user
permissions. Review `.soloua/mcp.json` / `.mcp.json` in an untrusted repository
before starting Soloua inside it, and do not commit secrets such as HTTP
`headers`, API keys, or `env` values; keep them in local untracked config
instead.
