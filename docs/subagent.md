# Subagent

`subagent` delegates a self-contained task to a fresh agent turn with its own
context, session file, model and tool scope. The parent receives only the
subagent's final reply plus the session id, so a large side task never fills
the parent's context. A run is either **blocking** (the default: the parent
waits in the tool call) or a **background job** (`background: true`: the parent
gets the session id at once and collects the result later with `wait`). Two
background jobs can run at the same time, which is how orthogonal tasks are
explored in parallel while the parent stays responsive.

## Mechanism

One subagent run is one forked engine process (`subagent.c`):

1. The parent validates the arguments (no fork on error), then `fork()`s.
2. The child inherits the loaded registries (skills, custom commands, custom
   tools, configuration), detaches the inherited MCP connections and starts
   private MCP servers, attaches a pinned session with `session_attach()`,
   applies the model and tool scope for this run, and runs one normal turn with
   `ask()`. Its stdin/stdout are `/dev/null`: it speaks only through its IPC
   pipe and session file.
3. Blocking: display events stream back over a pipe and are re-emitted on the
   parent's sink with an extra `"sub"` field holding the parent's tool call id.
   The child returns its final reply, model, request and token counts; the
   parent records those tokens in the session usage, so the parent turn's
   `turn_end` totals include the work the subagent did.
4. Background: the parent pre-creates the pinned session file, so the session
   id is the job handle. The child runs with no event forwarding, writes its
   result atomically to `<session>.result.json`, and exits; the parent keeps a
   zero-byte wake pipe whose close signals child exit. The parent records the
   job marker `<session>.job.json` and returns immediately. `wait` blocks on
   the wake pipes (or checks the result files) with a deadline and cancel flag;
   it never kills a job on timeout or Ctrl-C.

`fork()` is the concurrency boundary: each child owns its session file, its
MCP connections and its tool processes. There is no shared memory between
parent and children, and the parent's own turn loop stays synchronous.

The parent is blocked while a blocking child runs, so the child owns the
inherited registries for the duration; Ctrl-C / `soloua_cancel` unwinds the
child (`SIGTERM` then `SIGKILL`) and its process group. Background children
live in their own process group too: Ctrl-C in the parent does not kill them.
`soloua_close` (and a `soloua-web` pane closing with its worker) sends `SIGTERM`
to leftover jobs so they stop their private MCP servers, then removes their
job files.

## Arguments

| Argument | Meaning |
| --- | --- |
| `prompt` | Required for a run. The complete brief; the subagent has a fresh context and sees nothing of the parent conversation |
| `session` | Optional. A subagent session id (`session: <id>` line of a previous result) to resume; its stored messages become the subagent's context |
| `model` | Optional model id. Fresh session without it: the parent's model. Resume without it: the session's saved model. The choice persists in the session |
| `tools` | Optional allowlist of tool names for **this run only**. Omitted: every tool except `subagent`. Unknown names and an empty list are errors |
| `background` | Optional boolean. `true` starts a background job and returns at once; `false` (default) runs blocking |

The allowlist narrows, never widens: names must exist in the tool catalog
(built-in, custom, MCP). `subagent` can never be granted to a subagent, so
delegation depth is 1. `tools` is per call: resuming without it restores the
full set.

## Control operations

`wait`, `list` and `cancel` manage background jobs. They are sent instead of a
run and cannot be combined with `prompt`, `session`, `model`, `tools` or
`background`; only one of them per call.

| Argument | Meaning |
| --- | --- |
| `wait` | A job id (the session id printed when the job started) or `"any"` for the first job to finish. Blocks until one is done, `timeout` expires, or the turn is interrupted |
| `timeout` | Optional seconds for `wait` (default 60; `0` waits until one finishes). Only applies to `wait` |
| `list` | `true` lists this process's background jobs: `<id>: running, started <n>s ago` or `<id>: done (not collected), started <n>s ago` |
| `cancel` | A job id to stop: `SIGTERM` (unwind and stop MCP servers), then `SIGKILL`; job and result files are removed |

`wait` returns the same text as a blocking run (`session:` line, truncated
reply, stats line) and records the child's tokens in the parent session usage
at collection time. A `wait` timeout returns `still running: <ids>` with
`is_error` unset and leaves the jobs alive; an interrupted `wait` reports
`wait interrupted; background jobs keep running` with `is_error` set. Waiting
on an unknown or already collected id is an error.

## Sessions

Subagent sessions are ordinary pinned sessions in `.soloua_sessions/<id>.json`,
the same shape a `soloua-web` pane uses:

- a fresh subagent session records `"parent_session": "<parent id>"` so lineage
  is visible in the session list; a background parent writes the skeleton
  before forking, and its child fills in system prompt, tools and messages;
- `.soloua_sess.json` is never touched by a subagent;
- the parent's own session id is refused as `session`, because two writers must
  never share one file;
- any running subagent that resumes an existing session (blocking or
  background) atomically claims `<id>.job.json` before forking; another call
  naming that session is refused (`is busy with a subagent job; wait for it or
  cancel it first`). The marker records the parent and child pids; once both
  are gone it is swept as stale;
- a crash or cancel leaves the session file valid (temp file + `rename()`);
- any front end can resume a subagent session by id when no job owns it, and
  `soloua-web` can open it as a pane.

Background job files (`<id>.job.json`, `<id>.result.json`) live next to the
session file, are private (`0600`) and are removed when the job is collected,
canceled, or the engine closes.

## Result

```
session: <session id>
<final reply, truncated at 2000 lines / 50KB>

subagent: <model>, <N> requests, tokens <T> (prompt <P>, completion <C>), <W>s wall
```

A background spawn returns no reply yet:

```
session: <session id>
background: started; wait with {"wait": "<id>"} or {"wait": "any"} (no reply yet)
```

Failures keep the `session:` line when known and report
`subagent failed: <reason>` (`subagent interrupted`, `subagent timed out`,
`subagent exited before returning a result`, ...) with `is_error`.

## Events

Blocking child events are forwarded unchanged except for an added `"sub"` field:

```json
{"type":"tool_start","name":"read","args":{"path":"a.c"},"sub":"c1"}
```

Only display events cross back: `text`, `text_delta`, `text_end`, `reasoning`,
`reasoning_end`, `tool_start`, `tool_end`, `notice`, `provider_error`,
`context_compacted`. Lifecycle events (`request`, `response_ready`,
`turn_end`, `stream_start`) stay with the parent's own turn so pane and CLI
turn state is never confused by a child. Background jobs forward no events;
their progress is in their session file (openable as a web pane), and their
reply arrives when collected with `wait`.

The child's own turn still fires the plugin `turn_end` hook, with
`"subagent": true` in its context so plugins can tell it is a subagent turn
instead of a main agent turn.

Front ends render blocking nested events under the parent tool item:

- `soloua-web` shows them live inside the running tool card and hides them once
  the final output arrives; the broker does not parse them for pane state.
- The REPL prints nested tool activity as gray `  | name: args` lines only in
  verbose mode (`verbose = true` or `/verbose on`). In the default compact mode
  a blocking subagent collapses to the normal `--- tool use(N): ...` line with
  only the tool name. Nested text is ignored in both modes (the parent model
  already receives the final reply).

## Tool scope

`tool_allowed()` is the single gate: the model-facing schema, codemode's
`tools.*`/`ALL_TOOLS`, and `tool_execute()` all consult it. Codemode scripts
never see `subagent` and cannot call it; call it directly.

The subagent's system prompt appends the role note ("You are a subagent:
complete the task in the latest user message and reply with the result") and,
when `tools` is set, the restriction line. The schema is the hard guarantee.

## Concurrent work

Background jobs are for independent, self-contained tasks. Each child starts
its own private MCP server processes and owns its own session file, so tool
calls and session writes stay isolated. The workspace is shared: concurrent
children that edit the same files or run conflicting shell commands can still
race, so dispatch disjoint work or serialize writers in the prompt.

## Web UI

Sessions created by a subagent carry `parent_session` in the `op resume` rows.
The Sessions dialog hides them by default behind a "Show subagent sessions"
checkbox (persisted in `localStorage`). A background job runs under its pane
worker; closing the pane stops it through `soloua_close` cleanup, and its
session stays resumable afterwards.
