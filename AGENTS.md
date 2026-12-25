# AGENTS.md — Soloua

**If in doubt, think about what would Rob Pike do.**

Soloua is a tiny coding agent in C99: readline REPL, OpenAI-compatible provider, basic tools, and a LuaJIT codemode. Minimalism is a feature: prefer deleting code to adding layers.

## Build & Test

```sh
make          # build ./soloua (needs libcurl, json-c, readline, LuaJIT)
make test     # mock provider, no network/API key required
make sanitize # ASan + UBSan full suite
make coverage # gcov line/branch coverage with floors
make valgrind # Valgrind smoke suite
make valgrind-full # broader Valgrind suite with fd leak checks
```

`make test` runs `tests/soloua_tests.py`. Add a regression test for every bug fix or behavior change.

## Layout

- `main.c` — REPL, provider calls, session, slash commands, system prompt, tool dispatch.
- `util.c` — buffers, filesystem, temp files, truncation helpers.
- `tools.c` — built-in tools, custom tool definitions/schema, bash runner.
- `codemode.c` — LuaJIT sandbox, fork worker IPC, tool bridge, store, discovery, output format.
- `mcp.c` — minimal MCP stdio/HTTP client: config discovery, initialize/tools/list/tools/call, exposed as `mcp__<server>__<tool>`.
- `tuck.c` — context window resolution, deterministic compaction summary, and the `recall` tool.
- `plugin.c` — shared-library hook plugins: discovery, probe worker, C ABI vtable, `call_tool` bridge, event chains and failure policy; public ABI in `soloua_plugin.h`.
- `soloua.h` — shared types/API.
- `docs/codemode.md` — codemode contract; keep it in sync with behavior.
- `tests/soloua_tests.py` — end-to-end tests against a scripted mock server.
- `tests/valgrind.py` — Valgrind smoke/full runners; `tests/coverage.py` — gcov summary and thresholds.

## Rules

- Keep it minimal and C99-clean (`-Wall -Wextra`). No new dependencies or frameworks without a strong reason; reuse existing helpers.
- Respect ownership: buffers, JSON objects, and strings must have one clear owner; avoid leaks, double frees, and use-after-free.
- Preserve the codemode contract: `-- @options` first-line parsing, globals, discovery APIs, output/error formats, store rollback-on-failure and commit-on-success, limits, and hidden globals (`io`, `os`, `package`, `require`, `debug`, `ffi`, `jit`, `coroutine`, `dofile`, `loadfile`, `loadstring`, `getfenv`, `setfenv`).
- Tools run in a fork worker with JIT enabled. Timeout and Ctrl-C kill/reap the worker; never rely on Lua hooks. Tools execute in the parent and may have real side effects; only codemode store writes roll back on failure.
- Custom tools have two scopes: `project` (default, `.soloua/tools.json` at git root or cwd outside git) and `global` (config dir's `tools.json`). Those files are the only source: merge layers global < git root < cwd into an in-memory registry, never store custom tools in session files, never send definitions to the provider, refresh schema/system prompt on change, and keep them across `/clear`.
- Keep documentation and code comments in English. Update `README.md`, `README.zh.md` (Chinese README), `docs/codemode.md`, and tests together with user-visible behavior changes.
- Never commit `.soloua_sess.json` or generated artifacts; leave the build/test result verifiable.
- Release tags always use a `v` prefix (`v0.1.0`, `v0.1.1`), never bare version numbers.
