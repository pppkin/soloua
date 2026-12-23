# Project instructions and custom slash commands

Soloua loads project/user instructions into its built-in system prompt and supports small Markdown-defined slash commands. Both are read at startup; restart after changing files.

## AGENTS.md / CLAUDE.md instructions

At startup the built-in system prompt gets an environment block (`cwd`, OS, current shell, date, git root) and instruction files:

1. Config dir `AGENTS.md` (`~/.config/soloua/AGENTS.md` by default).
2. If the cwd is inside a git repository: `AGENTS.md` (or `CLAUDE.md` when `AGENTS.md` is absent) in the git root, then in each directory down to the cwd. Files are included in ancestor-to-descendant order.
3. If not inside a git repository: `AGENTS.md` (or `CLAUDE.md` when absent) in the cwd.

Each file contributes at most 32KB and all instruction content has a shared 64KB budget; truncated files get a `[truncated]` marker. Global instructions appear under `## Global instructions`, project files under `## Project instructions` with each file's path as a heading. For global instructions only `AGENTS.md` is checked (no `CLAUDE.md` fallback).

Setting `system_prompt` in the config file or `SOLOUA_SYSPROMPT` fully replaces the built-in prompt, so the environment block, global/project instructions, skills, and codemode host prompt are not injected.

## Custom slash commands

Add a Markdown file named `commands/<NAME>.md` (the base name `NAME` is the command) in:

1. Config dir `commands/<NAME>.md` (default `~/.config/soloua/commands/`).
2. When the cwd differs from the git root: git root `.soloua/commands/<NAME>.md`.
3. Current working directory `.soloua/commands/<NAME>.md`.

Same-named files are overridden by later locations (project overrides user). `NAME` may contain letters, digits, `_`, and `-`, up to 63 characters. Files are regular files ending in `.md`; subdirectories are not scanned. Built-in command names are reserved and cannot be replaced (such files are skipped).

### Command file format

```markdown
---
description: Run the full check suite and summarize failures.
---
Run `make test` and report any failures with the relevant output.

Extra instructions from the user:
$ARGUMENTS
```

- Front matter is optional and recognized only when the file starts with `---` on its own line and ends with a closing `---` line. Only `description:` is read from individual front matter lines; surrounding whitespace is stripped.
- Without a `description`, the first non-empty body line is used (up to 200 characters).
- The command body is capped at 64KB.
- `$ARGUMENTS` occurrences in the body are replaced with the text after `/NAME`. All occurrences are replaced. If the body has no `$ARGUMENTS` and arguments were given, `\n\n` plus the arguments is appended to the body. With no arguments and `$ARGUMENTS`, it is replaced by an empty string.

### Invocation

`/NAME [arguments]` sends the expanded body as a user task to the model (it is not a local shell command). Custom commands appear in `/help` and in Tab completion. Precedence for a slash name is: built-in commands, then custom commands, then discovered skills. An unknown `/...` prints `unknown command: ...`.

Use `!command` for local shell commands and see [docs/skills.md](skills.md) for Agent Skills, [docs/mcp.md](mcp.md) for MCP, and [docs/config.md](config.md) for configuration.
