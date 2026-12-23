# Soloua configuration reference

Soloua reads one line-oriented configuration file at startup. Environment variables override the file. Slash commands such as `/model`, `/reasoning`, `/temperature`, `/endpoint`, and `/api_key` then change the current process/session.

## Config file location

1. `$SOLOUA_CONFIG` when set (point it at the file itself).
2. Otherwise `$XDG_CONFIG_HOME/soloua/config`.
3. Otherwise `~/.config/soloua/config`.

The directory containing that file is the **config dir**. Besides `config` it is the default place for:

| Path | Purpose |
| --- | --- |
| `AGENTS.md` | Global instructions injected into the built-in system prompt |
| `skills/<name>/SKILL.md` | User Agent Skills ([docs/skills.md](skills.md)) |
| `commands/<name>.md` | User custom slash commands ([docs/instructions.md](instructions.md)) |
| `mcp.json` | User MCP stdio servers ([docs/mcp.md](mcp.md)) |

## File format

One `key = value` per line. Blank lines are ignored. `#` starts a comment and truncates the rest of the line (including inside a value). Surrounding whitespace around keys and values is trimmed; there is no quoting or multi-line syntax. An empty value keeps the default or means "auto-detect", except `session_header` where an empty value disables that header.

Malformed lines, invalid values, and unknown keys print a diagnostic to stderr and are otherwise ignored. The file is read only at startup; restart to apply changes.

## Settings

| Key | Environment variable | Default | Meaning |
| --- | --- | --- | --- |
| `endpoint` | `SOLOUA_ENDPOINT` | `https://example.com` | OpenAI-compatible API base URL; trailing `/` is removed. Replace the placeholder with your own endpoint |
| `api_key` | `SOLOUA_API_KEY` | unset | Sent as `Authorization: Bearer ...`; never sent in the request body |
| `model` | `SOLOUA_MODEL` | `model-id` | Model ID sent to `/chat/completions` and `/models` |
| `reasoning_effort` | `SOLOUA_REASON` | `high` | `reasoning_effort` request field |
| `temperature` | `SOLOUA_TEMP` | `0.7` | Sampling temperature (finite number) |
| `timeout` | `SOLOUA_TIMEOUT` | `120` | Default timeout in seconds for one shell command (`bash`); `<= 0` disables the shell timeout. MCP `tools/call` uses this value, or 600 seconds when it is `<= 0` |
| `system_prompt` | `SOLOUA_SYSPROMPT` | built-in | Fully replaces the built-in system prompt and skips environment/instruction injection |
| `tmpdir` | `SOLOUA_TMPDIR` | `$TMPDIR/soloua` or `/tmp/soloua` | Directory for truncated bash output and full codemode output; created if missing |
| `user_agent` | `SOLOUA_USER_AGENT` | `soloua/1.0` | Request `User-Agent`; must not contain control characters |
| `session_header` | `SOLOUA_SESSION_HEADER` | `x-opencode-session` | Header carrying the session UUID; an empty value disables it; must be a valid header name |
| `context_window` | `SOLOUA_CONTEXT_WINDOW` | `auto` | Model context window in tokens; `k`/`m` suffixes supported. `auto` reads `/models` and falls back to `128000` |
| `reserve_tokens` | `SOLOUA_RESERVE_TOKENS` | `16384` | Tokens reserved for the model reply when budgeting context compaction |
| `cut_at` | `SOLOUA_CUT_AT` | `1.0` | Compaction trigger ratio; must satisfy `0 < cut_at <= 1` |
| `shell` | `SOLOUA_SHELL` | automatic | Executable path used by the `bash` tool; validated as executable. If unset: `/bin/bash`, then `$SHELL`, then `/bin/sh` |
| `no_color` | `NO_COLOR` | `false` | Boolean (`true/false/yes/no/on/off/1/0`). Any non-empty `NO_COLOR` variable forces color off |

`TMPDIR` is used as the base for the default `tmpdir`; `SHELL` is a fallback shell only when `shell` is unset and `/bin/bash` is unavailable.

## Precedence

1. Built-in defaults.
2. Config file values.
3. Environment overrides (`SOLOUA_*`, plus `NO_COLOR` / `TMPDIR` / `SHELL` behavior above).
4. Session file `.soloua_sess.json` settings (`model`, `reasoning_effort`, `temperature`).

An explicit non-empty `model`, `reasoning_effort`, or `temperature` from the config file or environment at startup overrides the session file and is written back to it. Other settings are read from the file/environment and are not session state. `/model`, `/reasoning`, `/temperature`, `/endpoint`, and `/api_key` change the running session; `/endpoint` and `/api_key` do not touch the provider config file.

`api_key` is stored in the config file if you put it there; do not commit it, and `chmod 600` the file is recommended. `config.example` is a copyable template with all keys.

## Related environment variables

| Variable | Purpose |
| --- | --- |
| `SOLOUA_CONFIG` | Config file path; also determines the config dir (`dirname`) |
| `SOLOUA_MCP_CONFIG` | Extra MCP JSON file loaded last; see [docs/mcp.md](mcp.md) |
| `SOLOUA_MODEL`, `SOLOUA_REASON`, `SOLOUA_TEMP` | Useful in front of a subagent to give it a different setup |

See the project README for session files, slash commands, and context compaction details.
