# soloua-web: browser front end

`soloua-web` is a localhost HTTP front end for `libsoloua`: a directory picker
chooses a workspace, a session picker resumes a saved session or starts a new
one, and the chat view streams assistant text, reasoning, and tool calls. Any
number of panes can be open at once, including several panes in the same
workspace, and each one keeps working while you look at another.

Like the CLI, it is a thin front end: it links `libsoloua` and uses only
`libsoloua.h` (plus the inline helpers in `util.h`).

## Usage

```sh
make                      # builds ./soloua, libsoloua, and ./soloua-web
./soloua-web              # prints http://127.0.0.1:8787/ and the access token
./soloua-web --port 0 --root ~/Projects --config ~/.config/soloua/config
```

Options:

| Flag | Meaning |
| --- | --- |
| `--port N` | listen port on 127.0.0.1 (default 8787, `0` picks a free port) |
| `--root DIR` | filesystem picker root (default `$HOME`) |
| `--web-root DIR` | directory with `index.html`, `app.js`, `style.css` |
| `--config FILE` | soloua config file passed to every engine worker |
| `--token T` | access token: 1-100 printable characters, no spaces (default: random 16 bytes, printed at startup) |
| `--public-url URL` | reverse-proxy URL in front of the broker (repeatable), e.g. `https://me.example` |

The broker prints the listen URL and the access token on separate lines; the
token is never part of the URL. Opening the page shows a password field that
asks for the token and keeps it in the browser's `localStorage`, so later
visits to the same origin do not ask again; the token never reaches browser
history or server logs.
The SSE stream is `Transfer-Encoding: chunked`, sends a `retry:` hint, and
emits a `data: {"type":"ping"}` event every 2 seconds, so reverse proxies and
idle timers keep the connection open while a turn is thinking or a tool is
running, and the browser can tell a live stream from a half-open one.
All `/api` requests need the token in an `X-Soloua-Token` header (the SSE
stream uses `?token=` because `EventSource` cannot set headers), and the broker
rejects unknown `Host`/`Origin` headers.

### Session deep links

`soloua-web` accepts a deep link of the form
`/?workspace=<abs-path>&session=<session-id>` (also in the hash). On load it
focuses an already-open pane matching the workspace and session, or creates a
pinned pane for that workspace/session. Both parameters are optional; without
`workspace` the link only selects an existing pane. This is the hook external
notifiers (for example [`examples/raemote-notify`](../examples/raemote-notify/))
use to return from a notification tap to the right session. The broker does
not send notifications itself.

### Screen wake lock

The page requests a screen wake lock (`navigator.wakeLock.request("screen")`,
the standard Screen Wake Lock API) while the active pane is running a turn, and
releases it on `turn_end` or when switching to an idle pane. The browser drops
the lock while the tab is hidden and iOS Safari also requires a fresh user
gesture for every acquisition, so the page retries on `visibilitychange` and on
any pointer/key/touch interaction, and again if the browser releases a held
lock mid-turn. Requests are skipped silently when the API is
missing or denied; the page neither warns nor draws a lock indicator.

### Auto-scroll

The transcript follows new output (text, reasoning, tool calls) only while the
chat is already scrolled to the bottom (within a small slack in pixels).
Scrolling up to read history stops the follow; returning to the bottom resumes
it. Switching panes raises a transcript to its newest item.

### Behind a reverse proxy

The broker still binds 127.0.0.1 and still requires the token; put an
authenticating proxy (mTLS, HTTP basic auth, OAuth proxy, WireGuard/Tailscale)
in front of it and name its external URL with `--public-url`:

```sh
soloua-web --root ~/Projects --token "$(cat ~/.soloua_token)" \
           --public-url https://agent.example.com
```

`--public-url https://host[:port]` whitelists that host for the `Host` header
and `https://host[:port]` for the `Origin` header; requests carrying any other
`Host` or `Origin` are still 403, so a random web page cannot drive the agent
even through the proxy. Host and port may use `*` wildcards for proxies that
hand out dynamic names, e.g. `--public-url 'https://*.app.example:*'` for a
tunnel that maps each app to `<app>.app.example:<random port>`; the scheme is
always matched literally. Repeat the flag for several names. The broker prints
the matching `https://host/` URLs and the token at startup; keep the token out
of logs and proxy access logs. Your proxy must forward the `Host` header unchanged and
must not buffer the SSE stream (`proxy_buffering off` in nginx, or use HTTP/2
without buffering); the page uses root-relative asset URLs, so mount it at a
host root rather than under a path prefix.

The agent can run shell commands with your privileges, so the broker binds
127.0.0.1 only and must not be exposed to other machines. Never add a
permissive CORS policy; the token and the `Host`/`Origin` checks are what keep
a random web page from driving your shell.

## Architecture

```
browser (web/index.html, app.js, style.css)
   |  fetch POST/GET + one EventSource per pane
   v
soloua-web --port ... (web.c): single poll() loop, no threads
   |  HTTP/1.1, JSON, SSE; filesystem picker; pane table; auth
   |  one pipe pair per pane, JSON lines both ways
   v
soloua-web --engine-worker WORKSPACE SESSION CONFIG (worker.c)
   |  chdir(workspace), soloua_open, soloua_attach, soloua_send/soloua_op
   v
libsoloua
```

A pane is one engine worker process owning one context, one pinned session
(`soloua_attach`), and one working directory. A `subagent` call runs inside
that worker: the engine forks a child turn on its own pinned session, so the
broker needs no subagent concept; it just forwards the nested events, which
carry `"sub": "<parent tool call id>"`. The broker skips those for its pane
turn state and live snapshot, and `app.js` renders them inside the running
tool card until the parent tool output arrives. The engine keeps module state in
process globals and forks for provider calls, sandboxed codemode, shell tools,
MCP servers, and plugin hooks, so process-per-pane is the only concurrency
model that needs no engine changes and gives crash isolation for free. The
broker never calls the engine itself.

Panes never touch `.soloua_sess.json`: they read and write only
`.soloua_sessions/<id>.json` through `soloua_attach`, so two panes (even in
the same workspace) cannot clobber each other or the CLI's current session.
Session files are written through a temp file and `rename()`.

### Worker protocol

Worker argv is `soloua-web --engine-worker WORKSPACE SESSION CONFIG`; an empty
`SESSION` starts a fresh pinned session. stdin receives JSON-line commands
and stdout carries JSON-line output:

```
-> {"id":1,"cmd":"send","text":"..."}        <- {"res":1,"ok":true,"result":{"rc":0}}
-> {"id":2,"cmd":"op","op":"status","args":{}} <- {"res":2,"ok":true,"result":{...}}
-> {"id":3,"cmd":"shutdown"}
```

Engine events are forwarded verbatim (they never carry `res`). Before the
first command the worker emits `{"ready":true}` or
`{"ready":false,"error":"..."}`. `SIGUSR1` asks a running turn to stop
(`soloua_cancel`). Commands execute one at a time; the broker queues per pane.

### HTTP API

Every response is `Connection: close` except the SSE stream. Errors are JSON
`{"error":"..."}` with a matching status code.

| Route | Body | Result |
| --- | --- | --- |
| `GET /`, `/app.js`, `/style.css` | | static assets (no auth) |
| `GET /api/info` | | `root`, `version` |
| `GET /api/fs?path=` | | `root`, `path`, `parent`, `dirs` (`name`, `git`, `sessions`) |
| `POST /api/fs/mkdir` | `path`, `name` | `path` of the new folder under `path` |
| `GET /api/panes` | | `panes` (`id`, `workspace`, `session_id`, `alive`, `busy`) |
| `POST /api/panes` | `path`, `session_id`? | `id`, `workspace`, `session_id` (waits for worker ready) |
| `POST /api/panes/<id>/op` | `op`, `args`? | the engine op result |
| `POST /api/panes/<id>/send` | `text`, optional `images` | `queued`, `pending` (returns at once; `pending` counts waiting sends; outcome streams as `turn_end`) |
| `POST /api/panes/<id>/unqueue` | `index` | `ok`, `queued` (drops one waiting send) |
| `POST /api/panes/<id>/cancel` | | `ok` (`SIGUSR1` to the worker) |
| `POST /api/panes/<id>/close` | | `ok` |
| `GET /api/panes/<id>/state` | | `seq`, `busy`, `status`, `context`, `transcript` (`messages`, `compaction`?), `queued` (one coherent snapshot) |
| `GET /api/events` | `?since=p1:N,p2:M` | one SSE stream for every pane: `data: {"pane","seq","ev"}` (replayed per pane) or `{"type":"ping"}` |
| `GET /api/panes/<id>/events` | `?since=N`, or `Last-Event-ID` | single-pane SSE stream (`id: N`, `data: {...}`), replayed from `N` |

Every engine event gets a per-pane sequence number. The broker keeps a bounded
ring of recent events (256 events, 2 MiB) and a subscriber passes its cursors
to resume: `GET /api/events?since=p1:N,p2:M` replays every listed pane from its
cursor and then streams all panes live, while a single-pane subscriber uses
`?since=N` or `Last-Event-ID: N`. If a cursor is older than the ring, the
broker answers `{"type":"reset","pane":"pN"}` for that pane and keeps the
shared stream open (the single-pane endpoint closes it) so the client
refetches only that pane's `/state`. That makes the pane state a single
resumable log: `GET /state` carries the seq of the last event folded into it,
and a client always applies "snapshot, then events with a higher seq", so a
reconnect can miss neither events nor ordering.

The browser uses the multiplexed `/api/events` endpoint with one EventSource
per page, so any number of panes share a single streaming connection and the
HTTP/1.1 per-origin six-connection limit never applies to panes.

While a turn is running the worker is blocked in `soloua_send()` and cannot
answer ops; `/state` then builds the snapshot in the broker from cached
`status`/`context`, the pinned session file, and the streamed partial reply,
with `busy: true`.

Commands already queue per pane, so `POST /send` during a turn just waits its
turn: the broker starts the next send when `soloua_send()` returns, without
touching the engine. `busy`/`streaming` counts queue depth (`pending`), `/state`
lists waiting sends as `queued` (`text`, `images`), `unqueue` drops one, and a
queued send that did not start immediately announces itself with a broker event
`{"type":"user_message","text","images","queued"}` when its turn begins.

The picker only serves directories under `--root` (resolved with `realpath`)
and marks those holding `.git` or `.soloua_sessions`. Its path bar is an input:
type an absolute path and press Enter to jump there, which beats clicking down
a deep tree from a remote browser. There is no native OS file dialog anywhere
in the UI; every panel is an in-page dialog, so the whole front end works over
a plain HTTP reverse proxy.

### Front end

`web/app.js` is plain ES modules with no framework or build step. It keeps a
small item list per pane (user, assistant with reasoning/tools, notice, error,
stats) and renders incrementally while events stream; switching panes
re-renders from the model. Model text and tool output always go through
`textContent`, never `innerHTML`. The transcript op feeds
`transcriptToItems` on load and after a session switch; live events mutate
the same item shapes. A compaction is announced twice: `context_compacted`
streams a chat notice when it happens, and `transcript.compaction`
(`first_kept_index`, `tokens_before`, also in the busy-state snapshot) makes
`transcriptToItems` reinsert that notice after a reload; the context badge
shows `· compacted` while a session has a compaction.

`POST /send` only queues a turn, so a slow turn never leaves an HTTP request
open past a reverse proxy timeout; the composer and pane dot follow `turn_end`
over SSE instead. The Settings dialog opens immediately from the cached
pane status and loads the API-key hint and model list asynchronously, so it
stays responsive while a turn occupies the worker. While a turn runs, Send becomes Queue: the message waits in
the broker's pane queue, shows as a removable chip above the composer, and its
user bubble appears when the queued turn starts (or from `queued` on a page
reload). Each pane keeps its own unsent composer draft, so switching panes
never carries typed text into another workspace. The pane model is rebuilt from `GET /state` (status,
transcript, context at seq S) and then kept current from the shared SSE
stream: every event names its pane and seq, so duplicates are dropped and
replays apply exactly once. A silent stream is detected by the missing
2-second pings: EventSource cannot see SSE comments and a half-open TCP
connection never fires `onerror`, so the client reconnects the stream from its
current per-pane cursors after 7 seconds of silence. A `reset` event resyncs
only the named pane from `/state`. There are no other recovery paths or
client-side stream buffers.

The Settings dialog's "Compact transcript" toggle (persisted as
`localStorage["soloua.compact"]`) is view-only and re-renders the active pane:
compact mode folds each assistant step's tool cards into one expandable
`details.tool-group` row (`tools (N): read ×2, bash · 1 running`) and labels
reasoning with its character count while the cards and reasoning text stay one
click away.

Panels: sidebar pane list (state dot, close), header (workspace, session,
model, context usage, Sessions/Settings dialogs), chat, composer with Attach,
Send and Stop. Attach picks images (up to 4 per message); the browser decodes
each one, downscales it to at most 1568px on the long side as JPEG, and sends
it as `{"mime_type","data"}` base64 inside the `/send` body. Sent images render
as previews; a reloaded transcript shows the image count from `op transcript`. On narrow screens (phones) the sidebar becomes a slide-in drawer
toggled from the header, dialogs dock to the bottom, and tap targets and
16px inputs keep the layout usable on touch devices. The page mirrors
`visualViewport.height` and `visualViewport.offsetTop` into `--vvh`/`--vvt`
(and asks for `interactive-widget=resizes-content`), so the layout follows the
on-screen keyboard, undoes Safari's pan while typing, drops the safe-area
padding while the keyboard is up, and keeps the composer right above the
keyboard instead of being covered or floating above it. The Sessions dialog resumes a saved session or starts a new one
through `op resume` / `op clear`; Settings uses the existing `model`,
`reasoning`, `stream`, `temperature`, `endpoint`, `api_key`, and `model_ids`
ops.

Panes whose transcript is empty have no active session on screen, so
selecting or loading one opens the session list once when the workspace has
saved sessions to offer, instead of leaving a blank chat view.

Subagent sessions are ordinary sessions in `.soloua_sessions` with a
`parent_session` field; `op resume` rows include it, the Sessions dialog hides
them behind a "Show subagent sessions" checkbox by default, and any of them
can be opened as a pane or resumed by the parent agent by id.

Reloading the page reconnects to the panes the broker still has open and
reloads their state; turns keep running in their worker regardless of the
browser. While a turn is running the broker also answers the older `status`,
`transcript`, and `context` ops from its cached status/context and a snapshot
of the pinned session file plus the streamed partial reply, and the session
list (`op resume` without an `id`) from the workspace session directory through
`soloua_sessions()`. The Sessions dialog stays browsable during a turn but
disables resume and "Start new session" until it ends, since switching sessions
needs the busy worker.
A `?workspace=...&session=...` deep link is applied once after login: it
focuses the matching pane or opens one pinned to that session.

## Constraints

- One turn per pane at a time; other panes keep running in parallel.
- Each pane starts its own skills, MCP servers, and plugins, so opening many
  panes repeats that startup cost.
- Panes in one workspace share a working tree: parallel `bash`/`write`/`edit`
  calls can collide on files, exactly like two terminals in one directory.
  Use separate checkouts or `git worktree` for hard isolation.
- The engine resolves relative tool paths and shell commands from the process
  cwd; the worker does `chdir(workspace)` before `soloua_open`. Other front
  ends passing a `workspace` different from their cwd must do the same.
- No TLS, no multi-user auth. Loopback only; remote access is the job of a
  reverse proxy in front of it, declared with `--public-url`.

## Tests

`python3 tests/soloua_web_tests.py ./soloua-web` (also part of `make test` and
`make sanitize`) covers auth/host/origin checks, path traversal, streaming
events, tool execution inside the workspace, transcript and pinned-session
semantics, loading transcripts during a running turn, resuming and clearing
sessions, parallel panes across workspaces and within one workspace, cancel,
and the UI-facing ops. It uses the same
scripted mock provider as `tests/soloua_tests.py`; no network is needed.
