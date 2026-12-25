# Agent Skills

Soloua supports the Agent Skills `SKILL.md` format. Skills are discovered at startup and on `/refresh skills`, and their names, descriptions, and paths are injected into the built-in system prompt. Skill bodies are not preloaded; the model reads a `SKILL.md` with the `read` tool when a task matches.

## Discovery

Soloua scans the immediate subdirectories of each `skills/` directory for a `SKILL.md` file:

1. Config dir `skills/<name>/SKILL.md` (default `~/.config/soloua/skills/`).
2. When the cwd differs from the git root: git root `.agents/skills/<name>/SKILL.md`, then `.soloua/skills/<name>/SKILL.md`.
3. Current working directory `.agents/skills/<name>/SKILL.md`, then `.soloua/skills/<name>/SKILL.md`.

Only immediate subdirectories of those skill directories are checked. Same-named skills are overridden by later directories (so project skills override user skills, and `.soloua/skills` overrides `.agents/skills` at the same level). Skills are sorted by name for display.

## SKILL.md format

A skill lives at `skills/<dir-name>/SKILL.md`. The directory name is the fallback skill name. An optional YAML-like front matter block at the very start may set only `name:` and `description:`:

```markdown
---
name: release
description: Cut a release safely.
---
# Release

Run the test suite, update the changelog, tag, and publish.
```

Parsing is intentionally simple and line-based:

- Front matter is recognized only if the file starts with `---` followed by a newline, and ends at a closing `---` line.
- `name:` and `description:` are read from individual lines inside the front matter; surrounding whitespace and matching single/double quotes are stripped. Other keys and multi-line YAML values are not parsed.
- If `name` is missing or empty, the directory name is used.
- If `description` is missing or empty, Soloua uses the first non-empty body line, strips leading whitespace and a leading `#`, and caps it at 200 characters.

## System prompt and invocation

Only metadata is injected, under a `## Skills` section: each skill's name, description, and absolute `SKILL.md` path. The model is told to read the file with `read` when relevant.

- `/skills` lists all discovered skills as `name<TAB>description<TAB>path`.
- `/<skill-name> [arguments]` sends a normal model turn asking it to use that skill:
  ```text
  Use the skill "<name>". Read <path> with the read tool and follow its instructions.

  Task input:
  <arguments>
  ```
  The `Task input:` block is omitted when no arguments are given.

Built-in slash commands win over skills with the same name, and a same-named custom command takes precedence over a skill. Any text not starting with `/` is a normal task for the model.

## Notes

- Skills load at startup; use `/refresh skills` after adding, editing, or removing skills instead of restarting.
- Put project skills in `.soloua/skills/<name>/SKILL.md` (or `.agents/skills/...`) and commit them with the project if they should be shared.
- Skills do not have their own execution environment; their instructions tell the model how to use Soloua's normal tools.
