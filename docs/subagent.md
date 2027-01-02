# Subagent

`subagent` delegates a self-contained task to a fresh agent turn with its own
context, session file, model and tool scope. The parent stays blocked in the
tool call and receives only the subagent's final reply plus the session id, so
a large side task never fills the parent's context. A strong model can plan
while a cheaper model iterates, and the delegated conversation can be resumed
later instead of restarted.

## Mechanism

One subagent run is one forked engine process (`subagent.c`):

1. The parent validates the arguments (no fork on error), then `fork()`s.
2. The child inherits the loaded registries (skills, custom commands, custom
   tools, MCP servers, plugins, configuration), attaches a pinned session with
   `session_attach()`, applies the model and tool scope for this run, and runs
   one normal turn with `ask()`.
3. Display events stream back over a pipe and are re-emitted on the parent's
   sink with an extra `"sub"` field holding the parent's tool call id.
4. The child returns its final reply, model, request and token counts; the
   parent records those tokens in the session usage, so the parent turn's
   `turn_end` totals include the work the subagent did.

The parent is blocked while the child runs, so the child owns the inherited
MCP pipes and the process group is killed on Ctrl-C / `soloua_cancel`.

## Arguments

| Argument | Meaning |
| --- | --- |
| `prompt` | Required. The complete brief; the subagent has a fresh context and sees nothing of the parent conversation |
| `session` | Optional. A subagent session id (`session: <id>` line of a previous result) to resume; its stored messages become the subagent's context |
| `model` | Optional model id. Fresh session without it: the parent's model. Resume without it: the session's saved model. The choice persists in the session |
| `tools` | Optional allowlist of tool names for **this run only**. Omitted: every tool except `subagent`. Unknown names and an empty list are errors |

The allowlist narrows, never widens: names must exist in the tool catalog
(built-in, custom, MCP). `subagent` can never be granted to a subagent, so
delegation depth is 1. `tools` is per call: resuming without it restores the
full set.

## Sessions

Subagent sessions are ordinary pinned sessions in `.soloua_sessions/<id>.json`,
the same shape a `soloua-web` pane uses:

- a fresh subagent session records `"parent_session": "<parent id>"` so lineage
  is visible in the session list;
- `.soloua_sess.json` is never touched by a subagent;
- the parent's own session id is refused as `session`, because two writers must
  never share one file;
- a crash or cancel leaves the session file valid (temp file + `rename()`);
- any front end can resume a subagent session by id, and `soloua-web` can open
  it as a pane.

## Result

```
session: <session id>
<final reply, truncated at 2000 lines / 50KB>

subagent: <model>, <N> requests, tokens <T> (prompt <P>, completion <C>), <W>s wall
```

Failures keep the `session:` line when known and report
`subagent failed: <reason>` (`subagent interrupted`, `timed out`, ...) with
`is_error`.

## Events

Child events are forwarded unchanged except for an added `"sub"` field:

```json
{"type":"tool_start","name":"read","args":{"path":"a.c"},"sub":"c1"}
```

Only display events cross back: `text`, `text_delta`, `text_end`, `reasoning`,
`reasoning_end`, `tool_start`, `tool_end`, `notice`, `provider_error`,
`context_compacted`. Lifecycle events (`request`, `response_ready`,
`turn_end`, `stream_start`) stay with the parent's own turn so pane and CLI
turn state is never confused by a child.

Front ends render nested events under the parent tool item:

- `soloua-web` shows them live inside the running tool card and hides them once
  the final output arrives; the broker does not parse them for pane state.
- The REPL prints nested tool activity as gray `  | name: args` lines and
  ignores nested text (the parent model already receives the final reply).

## Tool scope

`tool_allowed()` is the single gate: the model-facing schema, codemode's
`tools.*`/`ALL_TOOLS`, and `tool_execute()` all consult it. Codemode scripts
never see `subagent` and cannot call it; call it directly.

The subagent's system prompt appends the role note ("You are a subagent:
complete the task in the latest user message and reply with the result") and,
when `tools` is set, the restriction line. The schema is the hard guarantee.

## Web UI

Sessions created by a subagent carry `parent_session` in the `op resume` rows.
The Sessions dialog hides them by default behind a "Show subagent sessions"
checkbox (persisted in `localStorage`).
