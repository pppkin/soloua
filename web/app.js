// soloua-web browser UI: panes (one per workspace) talk to the broker over
// JSON POSTs and one SSE stream per pane. No framework, no build step.

let TOKEN = "";
try { TOKEN = localStorage.getItem("soloua.token") || ""; } catch { TOKEN = ""; }
let COMPACT = false;
try { COMPACT = localStorage.getItem("soloua.compact") === "1"; } catch { COMPACT = false; }
const $ = (id) => document.getElementById(id);

const chatEl = $("chat");
const state = { panes: new Map(), order: [], active: null, deepLinkDone: false };

async function api(path, body) {
  const opts = { headers: { "X-Soloua-Token": TOKEN } };
  if (body !== undefined) {
    opts.method = "POST";
    opts.headers["Content-Type"] = "application/json";
    opts.body = JSON.stringify(body);
  }
  const res = await fetch(path, opts);
  const text = await res.text();
  let data = {};
  try { data = text ? JSON.parse(text) : {}; } catch { data = { error: text || "bad response" }; }
  if (!res.ok) {
    const err = new Error(data.error || `HTTP ${res.status}`);
    err.status = res.status;
    throw err;
  }
  return data;
}

function setToken(token) {
  TOKEN = token || "";
  try {
    if (TOKEN) localStorage.setItem("soloua.token", TOKEN);
    else localStorage.removeItem("soloua.token");
  } catch { /* private mode: keep the token in memory only */ }
}

function showLogin(message) {
  $("app").hidden = true;
  $("login").hidden = false;
  $("login-error").textContent = message || "";
  $("token").focus();
}

function showMain() {
  $("login").hidden = true;
  $("app").hidden = false;
}

function el(tag, cls, text) {
  const e = document.createElement(tag);
  if (cls) e.className = cls;
  if (text !== undefined && text !== null) e.textContent = text;
  return e;
}

function basename(path) {
  const parts = String(path || "").split("/").filter(Boolean);
  return parts.length ? parts[parts.length - 1] : "/";
}

function fmtTokens(n) {
  n = Number(n) || 0;
  return n >= 1000 ? (n / 1000).toFixed(1) + "k" : String(n);
}

function truncate(s, n) {
  s = String(s || "");
  return s.length > n ? s.slice(0, n) + "..." : s;
}

// Stick to the bottom only while the user is already there, so scrolling up to
// read history is never yanked back by streaming output.
const STICK_SLACK = 24;

function atBottom() {
  return chatEl.scrollHeight - chatEl.scrollTop - chatEl.clientHeight <= STICK_SLACK;
}

function scrollBottom() {
  chatEl.scrollTop = chatEl.scrollHeight;
}

// Keep the layout sized to the visual viewport: when the on-screen keyboard
// opens, iOS Safari leaves the layout viewport alone and Android Chrome only
// resizes it with interactive-widget=resizes-content. Pinning the app to
// visualViewport.height keeps the composer above the keyboard; the transcript
// stays at the bottom if it was following output there.
function syncViewport() {
  const vv = window.visualViewport;
  if (!vv) return;
  const stick = atBottom();
  document.documentElement.style.setProperty("--vvh", `${vv.height}px`);
  document.documentElement.style.setProperty("--vvt", `${vv.offsetTop}px`);
  document.body.classList.toggle("keyboard", window.innerHeight - vv.height > 120);
  if (stick) scrollBottom();
}

// Focus changes start the keyboard animation before the final resize lands,
// so re-measure once now and again when the animation settles.
function syncViewportSoon() {
  syncViewport();
  setTimeout(syncViewport, 60);
  setTimeout(syncViewport, 350);
}

if (window.visualViewport) {
  window.visualViewport.addEventListener("resize", syncViewport);
  window.visualViewport.addEventListener("scroll", syncViewport);
}
window.addEventListener("resize", syncViewport);
document.addEventListener("focusin", syncViewportSoon);
document.addEventListener("focusout", syncViewportSoon);
syncViewport();

// ---------------------------------------------------------------------------
// Pane state

function makePane(info) {
  const p = {
    id: info.id,
    workspace: info.workspace || "",
    sessionId: info.session_id || "",
    alive: info.alive !== false,
    items: [],
    images: [],
    queued: [],
    draft: "",
    running: !!info.busy,
    cur: null,
    status: null,
    ctx: null,
    sessionName: "",
    model: "",
    reasoning: "",
    loaded: false,
    prompted: false,
    seq: 0,
    lastSynced: Date.now(),
    turnEndSeq: 0,
    syncing: false,
  };
  state.panes.set(p.id, p);
  return p;
}

function activePane() {
  return state.active ? state.panes.get(state.active) : null;
}

function paneDead(p, reason) {
  if (!p.alive) return;
  p.alive = false;
  p.running = false;
  p.cur = null;
  p.queued = [];
  if (state.active === p.id) renderQueue(p);
  pushItem(p, { kind: "error", text: `engine exited${reason ? ": " + reason : ""}` });
  renderPaneList();
  updateComposer(p);
}

// ---------------------------------------------------------------------------
// Screen wake lock: keep a phone awake while the active pane runs a turn.
// navigator.wakeLock needs a secure context and a visible page; iOS Safari also
// demands a user gesture for every acquisition, so retry on any interaction and
// on visibilitychange. While a turn runs the header shows "awake" (or why not).

let wakeLock = null;
let wakeLockPending = false;
let wantWakeLock = false;

async function syncWakeLock() {
  const p = activePane();
  wantWakeLock = !!(p && p.alive && p.running);
  if (!wantWakeLock) {
    if (wakeLock) {
      const lock = wakeLock;
      wakeLock = null;
      try { await lock.release(); } catch { /* already released */ }
    }
    return;
  }
  if (wakeLock || wakeLockPending) return;
  if (!navigator.wakeLock || document.visibilityState !== "visible") return;
  wakeLockPending = true;
  try {
    const lock = await navigator.wakeLock.request("screen");
    wakeLockPending = false;
    if (!wantWakeLock || document.visibilityState !== "visible") {
      lock.release().catch(() => {});
      return;
    }
    wakeLock = lock;
    lock.addEventListener("release", () => {
      if (wakeLock !== lock) return;
      wakeLock = null;
      // The browser can drop the lock mid-turn; try again shortly.
      if (wantWakeLock && document.visibilityState === "visible") {
        setTimeout(syncWakeLock, 1000);
      }
    });
  } catch {
    wakeLockPending = false;
  }
}

document.addEventListener("visibilitychange", () => {
  if (document.visibilityState === "visible") syncWakeLock();
});
for (const ev of ["pointerdown", "touchstart", "touchend", "click", "keydown"]) {
  document.addEventListener(ev, () => { syncWakeLock(); }, { passive: true });
}

// ---------------------------------------------------------------------------
// Item model and rendering

function transcriptToItems(messages, compaction) {
  const items = [];
  if (compaction) {
    items.push({
      kind: "notice",
      text: `context compacted: ${compaction.tokens_before || 0} tokens summarized, kept from #${compaction.first_kept_index || 0}`,
    });
  }
  const toolsById = new Map();
  for (const m of messages || []) {
    if (m.role === "user") {
      items.push({ kind: "user", text: m.content || "", imageCount: m.images || 0 });
    } else if (m.role === "assistant") {
      const item = { kind: "assistant", text: m.content || "", reasoning: m.reasoning || "", tools: [] };
      for (const tc of m.tool_calls || []) {
        const fn = tc.function || {};
        let args = fn.arguments;
        if (typeof args === "string") {
          try { args = JSON.parse(args); } catch { /* keep raw string */ }
        }
        const tool = {
          id: tc.id,
          name: fn.name || "tool",
          args: args === undefined ? {} : args,
          output: null,
          error: false,
          running: false,
        };
        item.tools.push(tool);
        if (tc.id) toolsById.set(tc.id, tool);
      }
      items.push(item);
    } else if (m.role === "tool") {
      const tool = toolsById.get(m.tool_call_id);
      if (tool) tool.output = m.content || "";
      else items.push({ kind: "notice", text: `tool result: ${truncate(m.content || "", 200)}` });
    }
  }
  return items;
}

function toolNode(tool) {
  const d = el("details", "tool");
  const s = el("summary");
  s.appendChild(el("span", "tool-name", tool.name));
  const args = typeof tool.args === "string" ? tool.args : JSON.stringify(tool.args || {});
  s.appendChild(el("span", "tool-args", " " + truncate(args, 140)));
  d.appendChild(s);
  d.appendChild(el("div", "sub-log"));
  d.appendChild(el("pre", "tool-out"));
  tool._node = d;
  paintTool(tool);
  return d;
}

// Nested progress of a running subagent: one line per nested tool call or
// notice. It disappears when the parent tool ends and its output takes over.
function paintSub(tool) {
  const box = tool._node && tool._node.querySelector(".sub-log");
  if (!box) return;
  const log = tool.sub || [];
  box.hidden = !(tool.running && log.length);
  if (box.hidden) return;
  box.replaceChildren();
  for (const entry of log) {
    const line = el("div", "sub-line" + (entry.error ? " error" : ""));
    if (entry.text !== undefined) {
      line.textContent = entry.text;
    } else {
      const args = typeof entry.args === "string" ? entry.args : JSON.stringify(entry.args || {});
      line.textContent = `${entry.name} ${truncate(args, 100)}`;
    }
    box.appendChild(line);
  }
}

function paintTool(tool) {
  const d = tool._node;
  if (!d) return;
  d.className = "tool" + (tool.error ? " tool-error" : "") + (tool.running ? " tool-running" : "");
  paintSub(tool);
  const out = d.querySelector(".tool-out");
  if (out) {
    out.textContent = tool.running ? "running..." : (tool.output === null || tool.output === undefined ? "" : tool.output);
  }
  paintToolsGroup(tool._item);
}

function reasoningLabel(text) {
  return COMPACT && text ? `reasoning · ${text.length} chars` : "reasoning";
}

function toolGroupSummary(item) {
  const tools = item.tools || [];
  const counts = new Map();
  for (const t of tools) counts.set(t.name, (counts.get(t.name) || 0) + 1);
  const names = [...counts].map(([name, n]) => (n > 1 ? `${name} ×${n}` : name));
  let line = `tools (${tools.length}): ${names.join(", ")}`;
  const running = tools.filter((t) => t.running).length;
  const errors = tools.filter((t) => t.error).length;
  if (running) line += ` · ${running} running`;
  if (errors) line += ` · ${errors} error${errors > 1 ? "s" : ""}`;
  return line;
}

// Compact mode folds an assistant step's tool cards into one summary row.
function paintToolsGroup(item) {
  if (!item || !item._group) return;
  const summary = item._group.querySelector("summary");
  if (summary) summary.textContent = toolGroupSummary(item);
  const empty = !(item.tools && item.tools.length);
  item._group.hidden = empty;
  if (item._tools) item._tools.hidden = empty;
}

function setCompact(on) {
  COMPACT = !!on;
  try { localStorage.setItem("soloua.compact", COMPACT ? "1" : "0"); } catch { /* ignore */ }
  document.body.classList.toggle("compact", COMPACT);
  const p = activePane();
  if (p) renderChat(p);
}

function renderItem(item) {
  if (item.kind === "user") {
    const d = el("div", "msg user");
    const bubble = el("div", "bubble");
    if (item.text) bubble.appendChild(el("div", null, item.text));
    if (item.images && item.images.length) {
      const strip = el("div", "bubble-images");
      for (const url of item.images) {
        const img = document.createElement("img");
        img.src = url;
        img.alt = "attached image";
        strip.appendChild(img);
      }
      bubble.appendChild(strip);
    } else if (item.imageCount) {
      bubble.appendChild(el("div", "image-count", `${item.imageCount} image${item.imageCount > 1 ? "s" : ""}`));
    }
    d.appendChild(bubble);
    return d;
  }
  if (item.kind === "assistant") {
    item._node = null;
    item._body = null;
    item._reason = null;
    item._reasonSummary = null;
    item._reasonText = null;
    item._tools = null;
    item._group = null;
    const d = el("div", "msg assistant");
    const reason = el("details", "reasoning");
    const reasonSummary = el("summary", null, reasoningLabel(item.reasoning));
    reason.appendChild(reasonSummary);
    const reasonText = el("pre", "reason-text", item.reasoning || "");
    reason.appendChild(reasonText);
    reason.hidden = !item.reasoning;
    d.appendChild(reason);
    const body = el("div", "bubble", item.text || "");
    d.appendChild(body);
    const tools = el("div", "tools");
    for (const tool of item.tools || []) {
      tool._item = item;
      tools.appendChild(toolNode(tool));
    }
    if (COMPACT) {
      const group = el("details", "tool-group");
      group.appendChild(el("summary", null, toolGroupSummary(item)));
      group.appendChild(tools);
      group.hidden = !tools.children.length;
      tools.hidden = !tools.children.length;
      d.appendChild(group);
      item._group = group;
    } else {
      if (!tools.children.length) tools.hidden = true;
      d.appendChild(tools);
    }
    item._body = body;
    item._reason = reason;
    item._reasonSummary = reasonSummary;
    item._reasonText = reasonText;
    item._tools = tools;
    return d;
  }
  if (item.kind === "notice") return el("div", "notice", item.text);
  if (item.kind === "error") return el("div", "error", item.text);
  if (item.kind === "stats") return el("div", "stats", item.text);
  return el("div", "notice", item.text || "");
}

function appendNode(p, item) {
  if (state.active !== p.id) return;
  const stick = atBottom();
  const node = renderItem(item);
  item._node = node;
  chatEl.appendChild(node);
  if (stick) scrollBottom();
}

function pushItem(p, item) {
  p.items.push(item);
  appendNode(p, item);
}

function renderChat(p) {
  chatEl.replaceChildren();
  for (const item of p.items) {
    const node = renderItem(item);
    item._node = node;
    chatEl.appendChild(node);
  }
  scrollBottom();
}

function paintAssistant(p, item) {
  if (state.active !== p.id || !item._node) return;
  const stick = atBottom();
  item._body.textContent = item.text;
  item._reason.hidden = !item.reasoning;
  item._reasonText.textContent = item.reasoning;
  if (item._reasonSummary) item._reasonSummary.textContent = reasoningLabel(item.reasoning);
  if (stick) scrollBottom();
}

function lastAssistant(p) {
  for (let i = p.items.length - 1; i >= 0; i--) {
    if (p.items[i].kind === "assistant") return p.items[i];
  }
  return null;
}

function ensureAssistant(p) {
  if (p.cur) return p.cur;
  const item = { kind: "assistant", text: "", reasoning: "", tools: [] };
  p.items.push(item);
  p.cur = item;
  if (state.active === p.id) {
    const node = renderItem(item);
    item._node = node;
    chatEl.appendChild(node);
  }
  return item;
}

function findTool(p, id, name) {
  const a = p.cur || lastAssistant(p);
  if (!a) return null;
  if (id) {
    const byId = a.tools.find((t) => t.id === id);
    if (byId) return byId;
  }
  const byName = [...a.tools].reverse().find((t) => t.name === name);
  return byName || [...a.tools].reverse().find((t) => t.running) || null;
}

// ---------------------------------------------------------------------------
// Engine events

// Events of a running subagent carry "sub": the parent tool call id. They
// only decorate that tool item; pane-level state stays with the parent turn.
function applySubEvent(p, ev) {
  const tool = findTool(p, ev.sub);
  if (!tool) return;
  if (!tool.sub) tool.sub = [];
  if (ev.type === "tool_start") {
    tool.sub.push({ name: ev.name || "tool", args: ev.args || {}, running: true, error: false });
  } else if (ev.type === "tool_end") {
    const entry = [...tool.sub].reverse().find((e) => e.running && (!ev.name || e.name === ev.name));
    if (entry) {
      entry.running = false;
      entry.error = !!ev.is_error;
    }
  } else if (ev.type === "notice") {
    tool.sub.push({ text: ev.text || "" });
  }
  paintTool(tool);
}

function applyEvent(p, ev) {
  if (ev.sub) {
    applySubEvent(p, ev);
    return;
  }
  switch (ev.type) {
    case "request":
      p.cur = null;
      if (!p.running) {
        p.running = true;
        updateComposer(p);
        renderPaneList();
      }
      break;
    case "user_message": {
      // A queued send reached the front of the pane queue and its turn began.
      const remaining = Number(ev.queued) || 0;
      p.queued = remaining > 0 ? p.queued.slice(-remaining) : [];
      renderQueue(p);
      p.running = true;
      p.cur = null;
      updateComposer(p);
      pushItem(p, { kind: "user", text: ev.text || "", imageCount: Number(ev.images) || 0 });
      renderPaneList();
      break;
    }
    case "reasoning": {
      const a = ensureAssistant(p);
      a.reasoning += ev.text || "";
      paintAssistant(p, a);
      break;
    }
    case "text_delta":
    case "text": {
      const a = ensureAssistant(p);
      a.text += ev.text || "";
      paintAssistant(p, a);
      break;
    }
    case "tool_start": {
      const a = ensureAssistant(p);
      const tool = {
        id: ev.id,
        name: ev.name || "tool",
        args: ev.args || {},
        output: null,
        error: false,
        running: true,
      };
      if (!a.tools) a.tools = [];
      a.tools.push(tool);
      tool._item = a;
      if (state.active === p.id && a._node && a._tools) {
        const stick = atBottom();
        a._tools.hidden = false;
        if (a._group) a._group.hidden = false;
        a._tools.appendChild(toolNode(tool));
        paintToolsGroup(a);
        if (stick) scrollBottom();
      }
      break;
    }
    case "tool_end": {
      const tool = findTool(p, ev.id, ev.name);
      if (tool) {
        tool.running = false;
        tool.output = ev.output || "";
        tool.error = !!ev.is_error;
        paintTool(tool);
      }
      break;
    }
    case "notice":
      pushItem(p, { kind: "notice", text: ev.text || "" });
      break;
    case "provider_error": {
      const bits = [`provider error: ${ev.message || "request failed"}`];
      const where = [ev.method, ev.path].filter(Boolean).join(" ");
      if (where) bits.push(`${where} ${ev.endpoint || ""}`.trim());
      if (ev.body) bits.push(ev.body);
      pushItem(p, { kind: "error", text: bits.join("\n") });
      break;
    }
    case "context_compacted":
      pushItem(p, {
        kind: "notice",
        text: `context compacted: ${ev.before} -> ${ev.after} tokens` +
          (ev.kept_from !== undefined ? `, kept from #${ev.kept_from}` : ""),
      });
      break;
    case "turn_end": {
      p.running = p.queued.length > 0;
      const a = lastAssistant(p);
      if (a && ev.reply && a.text !== ev.reply) {
        a.text = ev.reply;
        paintAssistant(p, a);
      }
      const bits = [];
      if (ev.model) bits.push(ev.model);
      if (ev.duration !== undefined) bits.push(`${Number(ev.duration).toFixed(2)}s`);
      if (ev.total_tokens) bits.push(`${ev.total_tokens} tok`);
      if (ev.status && ev.status !== "ok") bits.push(ev.status);
      if (bits.length) pushItem(p, { kind: "stats", text: bits.join(" · ") });
      p.cur = null;
      p.turnEndSeq = p.seq;
      updateComposer(p);
      renderPaneList();
      if ($("sessions").open && state.active === p.id) {
        openSessionsDialog(p).catch(() => {});
      }
      refreshContext(p);
      break;
    }
    case "pane_exit":
      paneDead(p, ev.reason || "");
      break;
    default:
      break;
  }
}

// ---------------------------------------------------------------------------
// Pane state stream
//
// The broker is the single source of truth: GET /state returns one pane
// (status, transcript, context) at event seq S, and one multiplexed SSE stream
// per page (/api/events?since=p1:N,p2:M) replays each pane's missed events and
// streams every pane live. A pane state is always "snapshot, then events with a
// higher seq", so reconnecting can miss neither events nor ordering, and the
// browser needs a single streaming connection for any number of panes.

const STREAM_SILENCE_MS = 7000;

let stream = null;
let streamSeen = 0;

function closeStream() {
  if (stream) { stream.close(); stream = null; }
}

function cursorQuery() {
  const parts = [];
  for (const p of state.panes.values()) {
    if (p.loaded && p.alive) parts.push(`${p.id}:${p.seq}`);
  }
  return parts.join(",");
}

function connectStream() {
  closeStream();
  const since = cursorQuery();
  if (!since) return;
  const es = new EventSource(`/api/events?token=${encodeURIComponent(TOKEN)}&since=${since}`);
  stream = es;
  streamSeen = Date.now();
  es.onmessage = (m) => {
    if (stream !== es) return;
    streamSeen = Date.now();
    let msg;
    try { msg = JSON.parse(m.data); } catch { return; }
    if (msg.type === "ping") return;
    if (msg.type === "reset") {
      const p = msg.pane ? state.panes.get(msg.pane) : null;
      if (p) resyncPane(p);
      return;
    }
    if (!msg.pane || !msg.ev) return;
    const p = state.panes.get(msg.pane);
    if (!p || !p.alive) return;
    const seq = Number(msg.seq) || 0;
    if (seq && seq <= p.seq) return;
    if (seq) p.seq = seq;
    applyEvent(p, msg.ev);
  };
  es.onerror = () => {
    if (stream !== es) return;
    // A network drop reconnects on its own with the same cursors; already seen
    // seqs are ignored. Only a stream the browser gave up on needs a liveness
    // check and a fresh subscription.
    if (es.readyState !== 2) return;
    api("/api/panes").then((r) => {
      if (stream !== es) return;
      for (const p of state.panes.values()) {
        if (!p.alive) continue;
        const row = (r.panes || []).find((x) => x.id === p.id);
        if (!row || row.alive === false) paneDead(p, row ? "engine exited" : "pane closed");
      }
      connectStream();
    }).catch(() => {});
  };
}

function applyState(p, st) {
  p.seq = Number(st.seq) || 0;
  // A stale busy flag cannot win over a turn_end already applied at this seq.
  if (st.busy !== undefined) p.running = !!st.busy && p.seq > p.turnEndSeq;
  applyStatus(p, st.status || {});
  const tr = st.transcript || {};
  p.items = transcriptToItems(tr.messages || [], tr.compaction);
  p.cur = (tr.live === "text" || tr.live === "tool") ? lastAssistant(p) : null;
  const last = lastAssistant(p);
  if (p.running && last && last.tools && last.tools.length) {
    const tool = last.tools[last.tools.length - 1];
    if (tool.output === null) tool.running = true;
  }
  p.ctx = st.context || null;
  p.queued = (st.queued || []).map((q) => ({ text: q.text || "", images: Number(q.images) || 0 }));
  p.loaded = true;
  if (state.active === p.id) {
    renderChat(p);
    renderContext(p);
    renderQueue(p);
    updateComposer(p);
    renderAttachments();
  }
  renderPaneList();
  promptForSession(p).catch(() => {});
}

async function syncPane(p) {
  if (p.syncing || !p.alive) return;
  p.syncing = true;
  p.lastSynced = Date.now();
  closeStream();
  try {
    const st = await api(`/api/panes/${p.id}/state`);
    if (state.panes.has(p.id)) applyState(p, st);
  } finally {
    p.syncing = false;
  }
  if (state.panes.has(p.id)) connectStream();
}

function resyncPane(p) {
  syncPane(p).catch((e) => {
    if (e.status === 404 || e.status === 410) paneDead(p, "pane closed");
  });
}

// A half-open connection never fires onerror, so watch the stream heartbeat:
// pings arrive every 2s and silence means reconnecting from the current cursors.
setInterval(() => {
  const now = Date.now();
  if (stream) {
    if (stream.readyState !== 0 && now - streamSeen > STREAM_SILENCE_MS) connectStream();
    return;
  }
  let reopen = false;
  for (const p of state.panes.values()) {
    if (!p.alive || p.syncing) continue;
    if (!p.loaded) {
      if (now - p.lastSynced > STREAM_SILENCE_MS) resyncPane(p);
    } else reopen = true;
  }
  if (reopen) connectStream();
}, 1000);

// ---------------------------------------------------------------------------
// Engine operations

async function op(p, name, args) {
  const r = await api(`/api/panes/${p.id}/op`, { op: name, args: args || {} });
  if (r && r.error) throw new Error(r.error);
  return r || {};
}

function applyStatus(p, st) {
  p.status = st;
  p.sessionId = st.session_id || "";
  p.sessionName = st.session_name || "";
  p.model = st.model || "";
  p.reasoning = st.reasoning || "";
  if (st.workspace) p.workspace = st.workspace;
  renderHeader(p);
  renderPaneList();
}

async function refreshContext(p) {
  try {
    p.ctx = await op(p, "context");
    if (state.active === p.id) renderContext(p);
  } catch { /* pane may be gone */ }
}

async function openPane(p) {
  try {
    await syncPane(p);
  } catch (e) {
    if (e.status === 404 || e.status === 410) paneDead(p, "pane closed");
    else pushItem(p, { kind: "error", text: String(e.message || e) });
  }
}

// A pane with an empty transcript has no active session to show: open the
// session list once so the user picks a saved session instead of facing a
// blank page. Only when the workspace has sessions to offer.
async function promptForSession(p) {
  if (p.prompted || !p.loaded || !p.alive || p.running || p.items.length) return;
  if (state.active !== p.id || $("sessions").open || $("picker").open || $("settings").open) return;
  let list;
  try { list = await op(p, "resume", {}); } catch { return; }
  if (state.active !== p.id || $("sessions").open || !p.alive || p.running || p.items.length) return;
  if (!(list.sessions || []).length) {
    p.prompted = true;
    return;
  }
  openSessionsDialog(p);
}

// ---------------------------------------------------------------------------
// Header, sidebar, composer

function renderHeader(p) {
  if (state.active !== p.id) return;
  $("ws-path").textContent = p.workspace;
  const sess = p.sessionName || (p.sessionId ? p.sessionId.slice(0, 8) : "new session");
  $("sess-line").textContent = `${sess} · ${p.model || "?"} · ${p.reasoning || "?"}`;
  $("ws-path").title = p.workspace;
}

function renderContext(p) {
  const c = p.ctx;
  const e = $("ctx-bar");
  if (!c || !c.window) {
    e.textContent = "";
    return;
  }
  e.textContent = `ctx ${fmtTokens(c.estimated)}/${fmtTokens(c.window)}` +
    (c.compaction ? " · compacted" : "");
}

function renderPaneList() {
  const ul = $("pane-list");
  ul.replaceChildren();
  for (const id of state.order) {
    const p = state.panes.get(id);
    if (!p) continue;
    const li = el("li", "pane" + (state.active === id ? " active" : "") + (p.alive ? "" : " dead"));
    const main = el("button", "pane-main");
    main.appendChild(el("span", "pane-title", basename(p.workspace)));
    const sub = p.sessionName || (p.sessionId ? p.sessionId.slice(0, 8) : "new session");
    main.appendChild(el("span", "pane-sub", sub));
    main.title = p.workspace;
    main.onclick = () => selectPane(id);
    li.appendChild(main);
    li.appendChild(el("span", "dot" + (p.running ? " run" : p.alive ? " idle" : " dead")));
    const x = el("button", "pane-x", "\u00d7");
    x.title = "Close pane";
    x.onclick = (e) => {
      e.stopPropagation();
      closePane(p);
    };
    li.appendChild(x);
    ul.appendChild(li);
  }
}

function updateComposer(p) {
  if (state.active !== p.id) return;
  const alive = p.alive;
  $("send").disabled = !alive;
  $("send").textContent = p.running || p.queued.length ? "Queue" : "Send";
  $("stop").hidden = !p.running;
  $("input").disabled = !alive;
  $("btn-attach").disabled = !alive;
  $("btn-sessions").disabled = !alive;
  $("btn-settings").disabled = !alive;
  syncWakeLock();
}

function selectPane(id) {
  closeDrawer();
  state.active = id;
  const p = state.panes.get(id);
  if (!p) {
    showEmpty(true);
    $("input").value = "";
    return;
  }
  showEmpty(false);
  // Each pane keeps its own unsent draft.
  $("input").value = p.draft || "";
  autoGrow();
  renderHeader(p);
  renderChat(p);
  renderContext(p);
  renderQueue(p);
  updateComposer(p);
  renderAttachments();
  renderPaneList();
  promptForSession(p).catch(() => {});
}

function showEmpty(empty) {
  $("empty").hidden = !empty;
  $("pane-view").hidden = empty;
  document.body.classList.toggle("no-pane", empty);
  if (!empty) closeDrawer();
}

function openDrawer() {
  document.body.classList.add("drawer-open");
}

function closeDrawer() {
  document.body.classList.remove("drawer-open");
}

async function closePane(p) {
  try { await api(`/api/panes/${p.id}/close`, {}); } catch { /* ignore */ }
  state.panes.delete(p.id);
  state.order = state.order.filter((id) => id !== p.id);
  if (!state.panes.size) closeStream();
  if (state.active === p.id) {
    state.active = null;
    syncWakeLock();
    if (state.order.length) selectPane(state.order[0]);
    else {
      showEmpty(true);
      renderPaneList();
    }
  } else renderPaneList();
}

// ---------------------------------------------------------------------------
// Image attachments

const IMAGE_MAX_SIDE = 1568;
const IMAGE_MAX_COUNT = 4;

function loadImageEl(file) {
  return new Promise((resolve, reject) => {
    const url = URL.createObjectURL(file);
    const im = new Image();
    im.onload = () => { URL.revokeObjectURL(url); resolve(im); };
    im.onerror = () => { URL.revokeObjectURL(url); reject(new Error("cannot decode image")); };
    im.src = url;
  });
}

// Phone photos are downscaled in the browser so a turn stays a few hundred KB
// and well under the broker's request limit.
async function prepareImage(file) {
  const src = window.createImageBitmap ? await createImageBitmap(file) : await loadImageEl(file);
  const sw = src.width, sh = src.height;
  const scale = Math.min(1, IMAGE_MAX_SIDE / Math.max(sw, sh));
  const w = Math.max(1, Math.round(sw * scale));
  const h = Math.max(1, Math.round(sh * scale));
  const canvas = document.createElement("canvas");
  canvas.width = w;
  canvas.height = h;
  const ctx = canvas.getContext("2d");
  ctx.fillStyle = "#fff";
  ctx.fillRect(0, 0, w, h);
  ctx.drawImage(src, 0, 0, w, h);
  if (src.close) src.close();
  const url = canvas.toDataURL("image/jpeg", 0.85);
  return { mime_type: "image/jpeg", data: url.slice(url.indexOf(",") + 1), url };
}

function renderAttachments() {
  const p = activePane();
  const box = $("attachments");
  const imgs = p ? p.images : [];
  box.replaceChildren();
  box.hidden = !imgs.length;
  imgs.forEach((img, i) => {
    const chip = el("div", "attach-chip");
    const im = document.createElement("img");
    im.src = img.url;
    im.alt = "attached image";
    chip.appendChild(im);
    const x = el("button", "attach-x", "\u00d7");
    x.type = "button";
    x.title = "Remove image";
    x.onclick = () => {
      imgs.splice(i, 1);
      renderAttachments();
    };
    chip.appendChild(x);
    box.appendChild(chip);
  });
}

async function addImages(files) {
  const p = activePane();
  if (!p) return;
  for (const file of files) {
    if (p.images.length >= IMAGE_MAX_COUNT) {
      pushItem(p, { kind: "error", text: `at most ${IMAGE_MAX_COUNT} images per message` });
      break;
    }
    if (!file.type || !file.type.startsWith("image/")) continue;
    try {
      p.images.push(await prepareImage(file));
    } catch {
      pushItem(p, { kind: "error", text: `cannot read image ${file.name || ""}`.trim() });
    }
  }
  renderAttachments();
}

function renderQueue(p) {
  if (state.active !== p.id) return;
  const box = $("queue");
  box.replaceChildren();
  const items = p.alive ? p.queued : [];
  box.hidden = !items.length;
  items.forEach((q, i) => {
    const chip = el("div", "queue-chip");
    const label = q.text ? truncate(q.text, 80) : "image";
    const extra = q.images ? ` (${q.images} image${q.images > 1 ? "s" : ""})` : "";
    chip.appendChild(el("span", "queue-text", "queued: " + label + extra));
    const x = el("button", null, "\u00d7");
    x.type = "button";
    x.title = "Remove queued message";
    x.onclick = () => unqueue(p, i);
    chip.appendChild(x);
    box.appendChild(chip);
  });
}

async function unqueue(p, index) {
  try {
    const r = await api(`/api/panes/${p.id}/unqueue`, { index });
    p.queued = (r.queued || []).map((q) => ({ text: q.text || "", images: Number(q.images) || 0 }));
    renderQueue(p);
    updateComposer(p);
    renderPaneList();
  } catch (e) {
    pushItem(p, { kind: "error", text: String(e.message || e) });
  }
}

// ---------------------------------------------------------------------------
// Sending messages

function startUserTurn(p, text, imgs) {
  p.running = true;
  p.cur = null;
  updateComposer(p);
  renderPaneList();
  const item = { kind: "user", text, images: imgs.map((i) => i.url) };
  pushItem(p, item);
  return item;
}

function restoreInput(p, text, imgs, e) {
  p.images = imgs.concat(p.images);
  renderAttachments();
  const input = $("input");
  input.value = text;
  p.draft = text;
  autoGrow();
  pushItem(p, { kind: "error", text: String(e.message || e) });
  updateComposer(p);
  renderPaneList();
}

async function sendMessage() {
  const p = activePane();
  if (!p || !p.alive) return;
  const input = $("input");
  const text = input.value.trim();
  const imgs = p.images.slice();
  if (!text && !imgs.length) return;
  input.value = "";
  autoGrow();
  p.draft = "";
  p.images = [];
  renderAttachments();
  const payload = { text, images: imgs.map(({ mime_type, data }) => ({ mime_type, data })) };
  if (p.running || p.queued.length) {
    // Queued while a turn runs: the broker starts it when its turn comes and
    // streams a user_message event then.
    try {
      const r = await api(`/api/panes/${p.id}/send`, payload);
      if (r.pending > 0) {
        p.queued.push({ text, images: imgs.length });
        renderQueue(p);
        updateComposer(p);
      } else startUserTurn(p, text, imgs);
    } catch (e) {
      restoreInput(p, text, imgs, e);
    }
    return;
  }
  const item = startUserTurn(p, text, imgs);
  try {
    const r = await api(`/api/panes/${p.id}/send`, payload);
    if (r.pending > 0) {
      // Race: the broker was still busy, so it queued the send and will
      // announce the user message itself when the turn begins.
      const i = p.items.indexOf(item);
      if (i >= 0) p.items.splice(i, 1);
      p.queued.push({ text, images: imgs.length });
      if (state.active === p.id) renderChat(p);
      renderQueue(p);
      updateComposer(p);
    }
  } catch (e) {
    p.running = p.queued.length > 0;
    p.cur = null;
    const i = p.items.indexOf(item);
    if (i >= 0) p.items.splice(i, 1);
    if (state.active === p.id) renderChat(p);
    restoreInput(p, text, imgs, e);
  }
}

async function cancelTurn() {
  const p = activePane();
  if (!p || !p.alive) return;
  try { await api(`/api/panes/${p.id}/cancel`, {}); } catch (e) {
    pushItem(p, { kind: "error", text: String(e.message || e) });
  }
}

function autoGrow() {
  const input = $("input");
  input.style.height = "auto";
  input.style.height = Math.min(input.scrollHeight, 200) + "px";
}

// ---------------------------------------------------------------------------
// Path picker

let fsState = null;

async function openPicker() {
  const err = $("picker-error");
  err.textContent = "";
  $("picker-mkdir").hidden = true;
  $("picker-new-name").value = "";
  $("picker").showModal();
  await loadFs("");
}

async function createPickerFolder() {
  if (!fsState) return;
  const err = $("picker-error");
  err.textContent = "";
  const nameIn = $("picker-new-name");
  const name = nameIn.value.trim();
  if (!name) {
    err.textContent = "folder name is empty";
    return;
  }
  try {
    await api("/api/fs/mkdir", { path: fsState.path, name });
    nameIn.value = "";
    $("picker-mkdir").hidden = true;
    await loadFs(fsState.path);
  } catch (e) {
    err.textContent = String(e.message || e);
  }
}

async function loadFs(path) {
  const err = $("picker-error");
  err.textContent = "";
  try {
    const q = path ? `?path=${encodeURIComponent(path)}` : "";
    fsState = await api(`/api/fs${q}`);
  } catch (e) {
    err.textContent = String(e.message || e);
    return;
  }
  $("picker-path").value = fsState.path;
  const pathIn = $("picker-path");
  pathIn.onkeydown = (e) => {
    if (e.key !== "Enter") return;
    e.preventDefault();
    const v = pathIn.value.trim();
    if (v) loadFs(v);
  };
  const up = $("picker-up");
  up.disabled = !fsState.parent;
  up.onclick = () => {
    if (fsState.parent) loadFs(fsState.parent);
  };
  $("picker-choose").onclick = choosePickerPath;
  $("picker-new").onclick = () => {
    $("picker-mkdir").hidden = false;
    $("picker-new-name").focus();
  };
  $("picker-new-create").onclick = createPickerFolder;
  $("picker-new-name").onkeydown = (e) => {
    if (e.key === "Enter") {
      e.preventDefault();
      createPickerFolder();
    } else if (e.key === "Escape") {
      e.preventDefault();
      $("picker-mkdir").hidden = true;
    }
  };
  const list = $("picker-list");
  list.replaceChildren();
  if (!(fsState.dirs || []).length) {
    list.appendChild(el("li", "empty", "no subdirectories"));
    return;
  }
  for (const d of fsState.dirs) {
    const li = el("li", "dir");
    li.tabIndex = 0;
    li.appendChild(el("span", "dir-name", d.name + "/"));
    const tags = el("span", "tags");
    if (d.git) tags.appendChild(el("span", "tag", "git"));
    if (d.sessions) tags.appendChild(el("span", "tag", "sessions"));
    li.appendChild(tags);
    const enter = () => {
      const base = fsState.path === "/" ? "" : fsState.path;
      loadFs(base + "/" + d.name);
    };
    li.onclick = enter;
    li.onkeydown = (e) => {
      if (e.key === "Enter") enter();
    };
    list.appendChild(li);
  }
}

async function choosePickerPath() {
  if (!fsState) return;
  const err = $("picker-error");
  err.textContent = "";
  try {
    const r = await api("/api/panes", { path: fsState.path });
    $("picker").close();
    const p = makePane({ id: r.id, workspace: r.workspace });
    state.order.push(p.id);
    renderPaneList();
    selectPane(p.id);
    await openPane(p);
  } catch (e) {
    err.textContent = String(e.message || e);
  }
}

// ---------------------------------------------------------------------------
// Sessions dialog

async function openSessionsDialog(p) {
  p.prompted = true;
  const dlg = $("sessions");
  const list = $("sessions-list");
  const busy = p.running;
  dlg.querySelector(".dlg-hint").textContent = busy
    ? "A turn is running. Resume or start a session once it ends."
    : "Resume a saved session in this workspace, or start a new one.";
  let sessions = [];
  let listErr = "";
  try {
    sessions = (await op(p, "resume", {})).sessions || [];
  } catch (e) {
    listErr = String(e.message || e);
  }
  const showSub = $("show-subagents");
  try { showSub.checked = localStorage.getItem("soloua.showSubagents") === "1"; } catch { /* ignore */ }
  const render = () => {
    list.replaceChildren();
    if (listErr) list.appendChild(el("li", "error", listErr));
    for (const s of sessions) {
      if (s.parent_session && !showSub.checked) continue;
      const li = el("li", (s.id === p.sessionId ? "current" : "") + (busy ? " busy" : ""));
      const title = (s.name && s.name !== "-" ? s.name : String(s.id).slice(0, 8)) + ` · ${s.messages} msgs`;
      if (s.parent_session) title += " · subagent";
      li.appendChild(el("div", "s-title", title));
      li.appendChild(el("div", "s-meta", `${s.date} · ${s.summary}`));
      if (!busy) {
        const resume = async () => {
          try {
            await op(p, "resume", { id: s.id });
            dlg.close();
            await syncPane(p);
          } catch (e) {
            pushItem(p, { kind: "error", text: String(e.message || e) });
          }
        };
        li.tabIndex = 0;
        li.onclick = resume;
        li.onkeydown = (e) => {
          if (e.key === "Enter") resume();
        };
      }
      list.appendChild(li);
    }
  };
  showSub.onchange = () => {
    try { localStorage.setItem("soloua.showSubagents", showSub.checked ? "1" : "0"); } catch { /* ignore */ }
    render();
  };
  render();
  $("new-session").disabled = busy;
  $("new-session").onclick = async () => {
    try {
      await op(p, "clear");
      dlg.close();
      await syncPane(p);
    } catch (e) {
      pushItem(p, { kind: "error", text: String(e.message || e) });
    }
  };
  if (!dlg.open) dlg.showModal();
}

// ---------------------------------------------------------------------------
// Settings dialog

async function openSettingsDialog(p) {
  const dlg = $("settings");
  $("settings-error").textContent = "";
  const st = p.status || {};
  $("set-model").value = st.model || "";
  $("set-reasoning").value = st.reasoning || "";
  $("set-stream").checked = !!st.stream;
  $("set-compact").checked = COMPACT;
  $("set-temperature").value = st.temperature !== undefined ? st.temperature : "";
  $("set-endpoint").value = st.endpoint || "";
  $("set-apikey").value = "";
  $("set-apikey").placeholder = "loading\u2026";
  // Open now: api_key and model_ids queue behind a running turn, so awaiting
  // them first would freeze the dialog for minutes.
  if (!dlg.open) dlg.showModal();
  try {
    const key = await op(p, "api_key");
    if (dlg.open) {
      $("set-apikey").placeholder = key.set ? `configured (${key.length} chars)` : "not set";
    }
    const ids = await op(p, "model_ids");
    fillModels(ids.models || []);
  } catch (e) {
    if (dlg.open) $("settings-error").textContent = String(e.message || e);
  }
}

function fillModels(ids) {
  const dl = $("model-list");
  dl.replaceChildren();
  for (const id of ids) {
    const o = document.createElement("option");
    o.value = id;
    dl.appendChild(o);
  }
}

async function refreshModels(p) {
  const err = $("settings-error");
  err.textContent = "";
  try {
    await op(p, "models");
    const ids = await op(p, "model_ids");
    fillModels(ids.models || []);
  } catch (e) {
    err.textContent = String(e.message || e);
  }
}

async function applySettings(p) {
  const err = $("settings-error");
  err.textContent = "";
  try {
    const st = p.status || {};
    const model = $("set-model").value.trim();
    if (model && model !== (st.model || "")) await op(p, "model", { set: model });
    const reasoning = $("set-reasoning").value;
    if (reasoning && reasoning !== (st.reasoning || "")) await op(p, "reasoning", { set: reasoning });
    const stream = $("set-stream").checked;
    if (stream !== !!st.stream) await op(p, "stream", { set: stream ? "on" : "off" });
    const temp = $("set-temperature").value.trim();
    if (temp !== "" && Number(temp) !== Number(st.temperature)) await op(p, "temperature", { set: temp });
    const endpoint = $("set-endpoint").value.trim();
    if (endpoint && endpoint !== (st.endpoint || "")) await op(p, "endpoint", { set: endpoint });
    const apikey = $("set-apikey").value;
    if (apikey) await op(p, "api_key", { set: apikey });
    $("settings").close();
    await syncPane(p);
  } catch (e) {
    err.textContent = String(e.message || e);
  }
}

// ---------------------------------------------------------------------------
// Wiring

function wire() {
  const dlg = $("picker");
  dlg.addEventListener("close", () => $("picker-error").textContent = "");
  document.querySelectorAll("dialog [data-close]").forEach((btn) => {
    btn.onclick = () => btn.closest("dialog").close();
  });
  $("new-ws").onclick = openPicker;
  $("btn-menu").onclick = openDrawer;
  $("drawer-backdrop").onclick = closeDrawer;
  document.addEventListener("keydown", (e) => {
    if (e.key === "Escape") closeDrawer();
  });
  $("btn-sessions").onclick = () => {
    const p = activePane();
    if (p) openSessionsDialog(p);
  };
  $("btn-settings").onclick = () => {
    const p = activePane();
    if (p) openSettingsDialog(p);
  };
  $("send").onclick = sendMessage;
  $("stop").onclick = cancelTurn;
  $("btn-attach").onclick = () => $("file").click();
  $("file").onchange = async (e) => {
    const files = [...e.target.files];
    e.target.value = "";
    await addImages(files);
  };
  $("set-compact").onchange = () => setCompact($("set-compact").checked);
  $("input").addEventListener("input", () => {
    autoGrow();
    const p = activePane();
    if (p) p.draft = $("input").value;
  });
  $("input").addEventListener("keydown", (e) => {
    if (e.key === "Enter" && !e.shiftKey) {
      e.preventDefault();
      sendMessage();
    }
  });
  $("btn-fetch-models").onclick = () => {
    const p = activePane();
    if (p) refreshModels(p);
  };
  $("btn-apply-settings").onclick = () => {
    const p = activePane();
    if (p) applySettings(p);
  };
  $("login-form").addEventListener("submit", submitLogin);
  const narrow = window.matchMedia("(max-width: 720px)");
  const syncPlaceholder = () => {
    $("input").placeholder = narrow.matches
      ? "Message Soloua"
      : "Message Soloua (Enter to send, Shift+Enter for newline)";
  };
  narrow.addEventListener("change", syncPlaceholder);
  syncPlaceholder();
}

async function submitLogin(ev) {
  ev.preventDefault();
  const token = $("token").value.trim();
  if (!token) return;
  $("login-error").textContent = "";
  TOKEN = token;
  try {
    await api("/api/info");
  } catch (e) {
    TOKEN = "";
    $("login-error").textContent = e.status === 401
      ? "Invalid access token."
      : `cannot reach soloua-web: ${e.message || e}`;
    return;
  }
  setToken(token);
  $("token").value = "";
  showMain();
  await loadPanes();
}

function deepLinkTarget() {
  for (const raw of [location.search, location.hash.replace(/^#/, "")]) {
    if (!raw) continue;
    const q = new URLSearchParams(raw);
    const workspace = q.get("workspace") || "";
    const session = q.get("session") || "";
    if (workspace || session) return { workspace, session };
  }
  return null;
}

// Open a session link from a Raemote notification: focus an already-open pane
// or create one pinned to the linked session.
async function openDeepLink() {
  if (state.deepLinkDone) return false;
  const target = deepLinkTarget();
  if (!target) return false;
  state.deepLinkDone = true;
  for (const id of state.order) {
    const p = state.panes.get(id);
    if (!p || !p.alive) continue;
    if (target.workspace && p.workspace !== target.workspace) continue;
    if (target.session) {
      try { applyStatus(p, await op(p, "status")); } catch { continue; }
      if (p.sessionId !== target.session) continue;
    }
    selectPane(p.id);
    return true;
  }
  if (!target.workspace) return true;
  try {
    const body = { path: target.workspace };
    if (target.session) body.session_id = target.session;
    const r = await api("/api/panes", body);
    const p = makePane({ id: r.id, workspace: r.workspace, session_id: r.session_id || target.session });
    state.order.push(p.id);
    renderPaneList();
    selectPane(p.id);
    await openPane(p);
  } catch (e) {
    showEmpty(true);
    $("empty").textContent = `cannot open link: ${e.message || e}`;
  }
  return true;
}

async function loadPanes() {
  let r;
  try {
    r = await api("/api/panes");
  } catch (e) {
    if (e.status === 401) {
      setToken("");
      showLogin("Invalid access token.");
      return;
    }
    showMain();
    showEmpty(true);
    $("empty").textContent = `cannot reach soloua-web: ${e.message || e}`;
    return;
  }
  showMain();
  for (const row of r.panes || []) {
    const p = makePane(row);
    state.order.push(p.id);
  }
  renderPaneList();
  if (await openDeepLink()) return;
  if (state.order.length) {
    const p = state.panes.get(state.order[0]);
    selectPane(p.id);
    await openPane(p);
  } else {
    showEmpty(true);
  }
}

async function init() {
  document.body.classList.toggle("compact", COMPACT);
  wire();
  if (TOKEN) await loadPanes();
  else showLogin("");
}

init();
