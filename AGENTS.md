# AGENTS.md — Soloua

**If in doubt, think about what would Rob Pike do.**

Soloua is a tiny coding agent in C99: readline REPL, OpenAI-compatible provider, basic tools, and a LuaJIT codemode. Minimalism is a feature: prefer deleting code to adding layers.

## Build & Test

```sh
./autogen.sh  # git checkout only: generate configure and config.h.in
./configure   # generate Makefile and config.h
make          # build ./soloua (needs libcurl, json-c, readline, LuaJIT)
make test     # mock provider, no network/API key required
make sanitize # ASan + UBSan full suite
make coverage # gcov line/branch coverage with floors
make valgrind # Valgrind smoke suite
make valgrind-full # broader Valgrind suite with fd leak checks
make dist        # requires a git checkout; distcheck builds and tests the tarball
```

`make test` runs `tests/soloua_tests.py`. Add a regression test for every bug fix or behavior change. The version lives in `libsoloua.h` (`SOLOUA_VERSION`) and `configure.ac` reads it; derived library names, `Makefile`, and `config.h` are regenerated when it changes.

## Layout

- `configure.ac` / `Makefile.in` / `autogen.sh` — autoconf-only build: base/warning flags always applied (portable defaults, `--enable-native` opt-in), version derived from `libsoloua.h`, install dirs from `--prefix/--bindir/--libdir/--includedir`, platform names/ldflags from `${CC} -dumpmachine`.
- `libsoloua.h` — public engine library interface: open/start/send/cancel/op/close, plugin worker, event sink; `SOLOUA_API` exports and `SOLOUA_ABI_VERSION`/SONAME major.
- `engine.c` — engine base: events, shared helpers, lifecycle (`soloua_open`..`soloua_close`).
- `config.c` — configuration loading, validation and config query text.
- `provider.c` — HTTP provider calls, SSE stream parser, request body.
- `session.c` — session persistence, system prompt, resume/list/export, models.
- `skills.c` — skills and custom command discovery and metadata.
- `agent.c` — tool call dispatch and the agent turn loop.
- `ops.c` — `soloua_op` operations.
- `engine.h` — internal engine module interface: context field macros, config keys, cross-module prototypes.
- `main.c` — CLI front end: readline REPL, slash commands, completion, event rendering; includes only `libsoloua.h` (plus `util.h`).
- `web.c` — `soloua-web` broker: single poll() loop, HTTP/1.1 + SSE, filesystem picker, pane table, token/Host/Origin checks, one engine worker process per pane.
- `worker.c` — `soloua-web --engine-worker` process: chdir(workspace), `soloua_attach` pinned session, JSON-line protocol on stdio, SIGUSR1 cancels a turn.
- `web.h` — shared declarations for the two `soloua-web` translation units.
- `web/index.html`, `web/app.js`, `web/style.css` — dependency-free browser UI (panes, path picker, sessions, chat, settings).
- `util.h` / `util.c` — buffers, compact JSON helpers, filesystem, temp files, truncation helpers.
- `tools.c` — built-in tools, custom tool definitions/schema, bash runner.
- `codemode.c` — LuaJIT sandbox, fork worker IPC, tool bridge, store, discovery, output format.
- `mcp.c` — minimal MCP stdio/HTTP client: config discovery, initialize/tools/list/tools/call, exposed as `mcp__<server>__<tool>`.
- `subagent.c` — the `subagent` tool: one forked engine turn on a pinned session, nested event forwarding, model and tool scope.
- `tuck.c` — context window resolution, deterministic compaction summary, and the `recall` tool.
- `plugin.c` — shared-library hook plugins: discovery, probe worker, C ABI vtable, `call_tool` bridge, event chains and failure policy; public ABI in `soloua_plugin.h`.
- `soloua.h` — internal shared types/API and the engine context used by modules.
- `docs/library.md` — `libsoloua` public API, events, operations, linking.
- `docs/codemode.md` — codemode contract; keep it in sync with behavior.
- `docs/subagent.md` — subagent delegation contract: sessions, model and tool scope.
- `docs/config.md`, `docs/instructions.md`, `docs/skills.md`, `docs/mcp.md`, `docs/plugins.md` — user-facing feature guides.
- `docs/web.md` — `soloua-web` architecture, worker protocol, HTTP/SSE API, security constraints.
- `tests/soloua_tests.py` — end-to-end tests against a scripted mock server.
- `tests/soloua_web_tests.py` — end-to-end tests for `soloua-web` against mock providers.
- `tests/valgrind.py` — Valgrind smoke/full runners; `tests/coverage.py` — gcov summary and thresholds.

## Rules

- Keep it minimal and C99-clean (`-Wall -Wextra`). No new dependencies or frameworks without a strong reason; reuse existing helpers.
- `main.c` must use only `libsoloua.h` (plus `util.h` helpers); engine internals (`soloua.h`, `engine.h`, engine globals) belong behind the public API. Library objects compile with `-fPIC -fvisibility=hidden`; only `SOLOUA_API` functions may be exported. Keep `docs/library.md` in sync with events and ops, and bump `SOLOUA_ABI_VERSION` and `LIB_MAJOR` together on ABI breaks.
- Respect ownership: buffers, JSON objects, and strings must have one clear owner; avoid leaks, double frees, and use-after-free.
- Preserve the codemode contract: `-- @options` first-line parsing, globals, discovery APIs, output/error formats, store rollback-on-failure and commit-on-success, limits, and hidden globals (`io`, `os`, `package`, `require`, `debug`, `ffi`, `jit`, `coroutine`, `dofile`, `loadfile`, `loadstring`, `getfenv`, `setfenv`).
- Tools run in a fork worker with JIT enabled. Timeout and Ctrl-C kill/reap the worker; never rely on Lua hooks. Tools execute in the parent and may have real side effects; only codemode store writes roll back on failure.
- Custom tools have two scopes: `project` (default, `.soloua/tools.json` at git root or cwd outside git) and `global` (config dir's `tools.json`). Those files are the only source: merge layers global < git root < cwd into an in-memory registry, never store custom tools in session files, never send definitions to the provider, refresh schema/system prompt on change, and keep them across `/clear`.
- Keep documentation and code comments in English. Update `README.md`, `README.zh.md` (Chinese README), `docs/codemode.md`, and tests together with user-visible behavior changes.
- Never commit `.soloua_sess.json` or generated artifacts; leave the build/test result verifiable.
- License is LGPL-3.0-or-later (`LICENSE` = LGPLv3, `COPYING` = GPLv3 supplement); every source file carries the `SPDX-License-Identifier: LGPL-3.0-or-later` header. New source files must include it.
- Release tags always use a `v` prefix (`v0.1.0`, `v0.1.1`), never bare version numbers.
