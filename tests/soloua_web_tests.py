#!/usr/bin/env python3
# Copyright (C) 2026 Soloua authors
# SPDX-License-Identifier: LGPL-3.0-or-later

"""Offline end-to-end tests for soloua-web against a scripted mock provider.

Usage: python3 tests/soloua_web_tests.py [path-to-soloua-web]
"""
import atexit
import http.client
import json
import os
import re
import shutil
import signal
import subprocess
import sys
import tempfile
import threading
import time
from http.server import BaseHTTPRequestHandler, HTTPServer

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import soloua_tests as base  # mock Handler/Server and shared check counters

WEB = os.path.abspath(sys.argv[1] if len(sys.argv) > 1 else "./soloua-web")
TMP_ROOTS = []


def cleanup():
    for d in TMP_ROOTS:
        shutil.rmtree(d, ignore_errors=True)


atexit.register(cleanup)


def make_dir(files=None):
    d = tempfile.mkdtemp(prefix="soloua-web-test-")
    TMP_ROOTS.append(d)
    for rel, content in (files or {}).items():
        p = os.path.join(d, rel)
        if os.path.dirname(p):
            os.makedirs(os.path.dirname(p), exist_ok=True)
        with open(p, "w") as f:
            f.write(content)
    return d


# ---------------------------------------------------------------------------
# Mock providers

class RuleHandler(base.Handler):
    """Answers each request from server.reply_fn(req), deterministic under
    concurrent panes (no shared response index)."""

    def do_POST(self):
        n = int(self.headers.get("Content-Length", "0"))
        raw = self.rfile.read(n) if n else b""
        req = json.loads(raw)
        self.server.requests.append(req)
        msg = self.server.reply_fn(req)
        usage = {"prompt_tokens": 10, "completion_tokens": 5, "total_tokens": 15}
        if req.get("stream") is True:
            self._sse(msg, usage)
        else:
            self._send(200, {
                "id": "mock-response", "model": "mock/model",
                "choices": [{"index": 0, "message": msg, "finish_reason": "stop"}],
                "usage": usage,
            })


def start_httpd(handler):
    httpd = HTTPServer(("127.0.0.1", 0), handler)
    httpd.requests = []
    httpd.models = [{"id": "mock/model", "context_length": 128000}]
    httpd.models_status = 200
    httpd.models_error = "models unavailable"
    httpd.post_status = 200
    httpd.post_error = "chat unavailable"
    httpd.post_headers = []
    httpd.usage = None
    httpd.force_json = False
    return httpd


class RuleServer:
    def __init__(self, scripts):
        self.httpd = start_httpd(RuleHandler)

        def reply_fn(req):
            marker = ""
            for m in reversed(req.get("messages", [])):
                if m.get("role") != "user":
                    continue
                c = m.get("content", "")
                if isinstance(c, list):
                    c = "".join(p.get("text", "") for p in c
                                if isinstance(p, dict) and p.get("type") == "text")
                marker = c
                break
            script = scripts.get(marker, [{"role": "assistant", "content": "ok"}])
            msgs = req.get("messages", [])
            last_user = max((i for i, m in enumerate(msgs) if m.get("role") == "user"), default=-1)
            done = sum(1 for m in msgs[last_user + 1:] if m.get("role") == "assistant")
            if done >= len(script):
                return {"role": "assistant", "content": "done"}
            return script[done]

        self.httpd.reply_fn = reply_fn
        self.thread = threading.Thread(
            target=lambda: self.httpd.serve_forever(poll_interval=0.02), daemon=True)
        self.thread.start()

    @property
    def port(self):
        return self.httpd.server_address[1]

    @property
    def requests(self):
        return self.httpd.requests

    def close(self):
        self.httpd.shutdown()
        self.httpd.server_close()


class SlowHandler(base.Handler):
    def do_POST(self):
        n = int(self.headers.get("Content-Length", "0"))
        raw = self.rfile.read(n) if n else b""
        self.server.requests.append({"raw": raw.decode(errors="replace")})
        time.sleep(5)
        try:
            self._send(200, {
                "id": "slow", "model": "mock/model",
                "choices": [{"index": 0, "message": {"role": "assistant", "content": "late"},
                             "finish_reason": "stop"}],
                "usage": {"prompt_tokens": 1, "completion_tokens": 1, "total_tokens": 2},
            })
        except Exception:
            pass


class SlowServer(RuleServer):
    def __init__(self):
        self.httpd = start_httpd(SlowHandler)
        self.thread = threading.Thread(
            target=lambda: self.httpd.serve_forever(poll_interval=0.02), daemon=True)
        self.thread.start()


class GatedStreamHandler(base.Handler):
    def do_POST(self):
        n = int(self.headers.get("Content-Length", "0"))
        raw = self.rfile.read(n) if n else b""
        self.server.requests.append(json.loads(raw))
        self.send_response(200)
        self.send_header("Content-Type", "text/event-stream")
        self.send_header("Cache-Control", "no-cache")
        self.end_headers()

        def chunk(delta, finish=None):
            o = {"id": "mock-stream", "object": "chat.completion.chunk",
                 "model": "mock/model",
                 "choices": [{"index": 0, "delta": delta, "finish_reason": finish}]}
            self.wfile.write(("data: " + json.dumps(o) + "\n\n").encode())
            self.wfile.flush()

        chunk({"role": "assistant"})
        chunk({"content": "partial "})
        self.server.partial_sent.set()
        self.server.release.wait(5)
        try:
            chunk({"content": "answer"}, finish="stop")
            self.wfile.write(b"data: [DONE]\n\n")
            self.wfile.flush()
        except (BrokenPipeError, ConnectionResetError):
            pass


class GatedStreamServer(RuleServer):
    def __init__(self):
        self.httpd = start_httpd(GatedStreamHandler)
        self.httpd.partial_sent = threading.Event()
        self.httpd.release = threading.Event()
        self.thread = threading.Thread(
            target=lambda: self.httpd.serve_forever(poll_interval=0.02), daemon=True)
        self.thread.start()


# ---------------------------------------------------------------------------
# Broker client

class Web:
    def __init__(self, root, server, extra_env=None, args=None):
        self.scratch = tempfile.mkdtemp(prefix="soloua-web-tmp-")
        TMP_ROOTS.append(self.scratch)
        env = os.environ.copy()
        env.update({
            "SOLOUA_ENDPOINT": f"http://127.0.0.1:{server.port}/api",
            "SOLOUA_API_KEY": "test",
            "NO_COLOR": "1",
            "SOLOUA_TMPDIR": self.scratch,
            "SOLOUA_CONFIG": os.path.join(self.scratch, "no-such-config"),
            "HOME": self.scratch,
        })
        if extra_env:
            env.update(extra_env)
        self.proc = subprocess.Popen(
            [WEB, "--port", "0", "--root", root] + list(args or []),
            env=env, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
        line = self.proc.stdout.readline()
        self.startup_line = line
        m = re.search(r"http://127\.0\.0\.1:(\d+)/\s*$", line)
        tline = self.proc.stdout.readline()
        tm = re.search(r"access token:\s*([0-9a-f]+)", tline)
        if not m or not tm:
            err = self.proc.stderr.read() if self.proc.poll() is not None else ""
            raise RuntimeError(f"soloua-web did not print a URL and token: {line!r} {tline!r} {err}")
        self.port = int(m.group(1))
        self.token = tm.group(1)

    def request(self, method, path, body=None, token=True, headers=None):
        conn = http.client.HTTPConnection("127.0.0.1", self.port, timeout=15)
        h = {}
        if token:
            h["X-Soloua-Token"] = self.token
        data = None
        if body is not None:
            data = json.dumps(body)
            h["Content-Type"] = "application/json"
        if headers:
            h.update(headers)
        conn.request(method, path, body=data, headers=h)
        r = conn.getresponse()
        raw = r.read()
        status = r.status
        conn.close()
        try:
            parsed = json.loads(raw) if raw else {}
        except Exception:
            parsed = {"raw": raw.decode(errors="replace")}
        return status, parsed

    def get(self, path, **kw):
        return self.request("GET", path, **kw)

    def post(self, path, body=None, **kw):
        return self.request("POST", path, body=body if body is not None else {}, **kw)

    def op(self, pane, name, args=None):
        status, j = self.post(f"/api/panes/{pane}/op", {"op": name, "args": args or {}})
        return status, j

    def create(self, path, session_id=None):
        body = {"path": path}
        if session_id:
            body["session_id"] = session_id
        status, j = self.post("/api/panes", body)
        return status, j

    def send(self, pane, text, images=None):
        body = {"text": text}
        if images is not None:
            body["images"] = images
        return self.post(f"/api/panes/{pane}/send", body)

    def send_turn(self, pane, text, timeout=15, images=None):
        events = []

        def read_events():
            events.extend(self.events_until(pane, {"turn_end"}, timeout=timeout))

        t = threading.Thread(target=read_events)
        t.start()
        time.sleep(0.12)
        st, j = self.send(pane, text, images)
        t.join(timeout)
        return st, j, events

    def events_until(self, pane, types, timeout=10):
        """Reads the pane SSE stream until an event of a wanted type arrives."""
        events = []
        conn = http.client.HTTPConnection("127.0.0.1", self.port, timeout=timeout)
        conn.request("GET", f"/api/panes/{pane}/events?token={self.token}")
        r = conn.getresponse()
        deadline = time.time() + timeout
        try:
            while time.time() < deadline:
                line = r.readline()
                if not line:
                    break
                line = line.decode(errors="replace").strip()
                if not line.startswith("data: "):
                    continue
                ev = json.loads(line[6:])
                events.append(ev)
                if ev.get("type") in types:
                    break
        except Exception:
            pass
        conn.close()
        return events

    def close(self):
        self.proc.terminate()
        try:
            self.proc.wait(timeout=5)
        except subprocess.TimeoutExpired:
            self.proc.kill()
            self.proc.wait(timeout=5)
        for stream in (self.proc.stdout, self.proc.stderr):
            try:
                stream.close()
            except Exception:
                pass


def tool_call(name, arguments, call_id="c1"):
    return base.tool_call(name, arguments, call_id)


def event_types(events):
    return [e.get("type") for e in events]


# ---------------------------------------------------------------------------
# Tests

def test_http_auth_fs_and_static():
    root = make_dir({"ws/.git/HEAD": "ref: refs/heads/main\n", "ws/a.txt": "x", "other/b.txt": "y"})
    outside = make_dir()
    srv = RuleServer({})
    web = Web(root, srv)
    try:
        base.check("#" not in web.startup_line and web.token not in web.startup_line,
                   "startup URL does not carry the token", web.startup_line)
        st, page = web.get("/", token=False)
        base.check(st == 200, "index served", str(page))
        html = page.get("raw", "")
        base.check('id="token" type="password"' in html,
                   "index has a password input for the access token", html[:200])
        st, app = web.get("/app.js", token=False)
        base.check(st == 200, "app.js served")
        js = app.get("raw", "")
        base.check("if (stick) scrollBottom();" in js,
                   "app.js only follows output while scrolled to the bottom", js[:200])
        base.check('navigator.wakeLock.request("screen")' in js and
                   '"touchend", "click", "keydown"' in js,
                   "app.js retries the wake lock on user interaction", js[:200])
        base.check("visualViewport" in js and "interactive-widget=resizes-content" in html,
                   "mobile layout follows the on-screen keyboard", html[:200])
        base.check(js.count("p.alive = false") == 1,
                   "a transient SSE failure never marks the pane dead", str(js.count("p.alive = false")))
        st, _ = web.get("/style.css", token=False)
        base.check(st == 200, "style.css served")
        st, _ = web.get("/nope.js", token=False)
        base.check(st == 404, "unknown static path is 404")

        st, _ = web.get("/api/panes", token=False)
        base.check(st == 401, "api without token is 401")
        st, _ = web.get("/api/panes", token=False, headers={"X-Soloua-Token": "0" * 32})
        base.check(st == 401, "api with wrong token is 401")
        st, _ = web.get("/api/panes", headers={"Host": "evil.example"})
        base.check(st == 403, "bad Host header is rejected")
        st, _ = web.post("/api/panes", {"path": root},
                         headers={"Origin": "http://evil.example"})
        base.check(st == 403, "foreign Origin is rejected")

        st, fs = web.get("/api/fs")
        names = {d["name"]: d for d in fs.get("dirs", [])}
        base.check(st == 200 and fs.get("root") == root, "fs lists the root", str(fs))
        base.check("ws" in names and names["ws"]["git"] is True, "fs flags git repos", str(names))
        base.check("other" in names and names["other"]["git"] is False, "fs flags plain dirs", str(names))

        st, sub = web.get("/api/fs?path=" + root + "/ws")
        base.check(st == 200 and sub.get("parent") == root, "fs walks down with parent", str(sub))
        st, up = web.get("/api/fs?path=" + root)
        base.check(st == 200 and up.get("parent") is None, "fs root has no parent", str(up))
        st, _ = web.get("/api/fs?path=/etc")
        base.check(st == 403, "fs outside root is 403", str(_))
        st, _ = web.get("/api/fs?path=" + root + "/ws/a.txt")
        base.check(st == 400, "fs on a file is 400")
        st, _ = web.get("/api/fs?path=" + root + "/missing")
        base.check(st == 404, "fs on a missing path is 404")
        st, _ = web.create(outside)
        base.check(st == 403, "creating a pane outside root is 403")
        st, info = web.get("/api/info")
        base.check(st == 200 and info.get("root") == root and info.get("version"),
                   "info reports root and version", str(info))
    finally:
        web.close()
        srv.close()


def test_public_url_for_reverse_proxy():
    root = make_dir({"ws/.git/HEAD": "ref: refs/heads/main\n"})
    srv = RuleServer({})
    web = Web(root, srv, args=["--public-url", "https://agent.example",
                               "--public-url", "https://box.example:8443/x"])
    try:
        h = {"Host": "agent.example", "Origin": "https://agent.example"}
        st, page = web.get("/", token=False, headers=h)
        base.check(st == 200, "static served through the proxy Host", str(page))
        st, fs = web.get("/api/fs", headers=h)
        base.check(st == 200 and fs.get("root") == root,
                   "api works with the proxy Host and Origin", str(fs))
        st, pane = web.post("/api/panes", {"path": root,
                                           "session_id": ""},
                            headers={"Host": "agent.example",
                                     "Origin": "https://agent.example"})
        base.check(st == 200 and pane.get("id"),
                   "pane creation works through the proxy", str(pane))
        st, _ = web.get("/api/fs", headers={"Host": "evil.example",
                                            "Origin": "https://evil.example"})
        base.check(st == 403, "hosts outside the whitelist stay rejected")
        st, _ = web.get("/api/fs", headers={"Host": "agent.example",
                                            "Origin": "http://agent.example"})
        base.check(st == 403, "plain-http Origin is rejected for an https proxy")
        st, _ = web.get("/api/fs", headers={"Host": "box.example:8443",
                                            "Origin": "https://box.example:8443"})
        base.check(st == 200, "second whitelisted proxy host is accepted", str(_))
    finally:
        web.close()
        srv.close()


def test_public_url_wildcards():
    root = make_dir({})
    srv = RuleServer({})
    web = Web(root, srv, args=["--public-url", "https://*.app.example:*"])
    try:
        h = {"Host": "ws1.app.example:8443", "Origin": "https://ws1.app.example:8443"}
        st, fs = web.get("/api/fs", headers=h)
        base.check(st == 200 and fs.get("root") == os.path.realpath(root),
                   "wildcard public url accepts a dynamic proxy host and port", str(fs))
        st, page = web.get("/app.js", token=False, headers=h)
        base.check(st == 200, "wildcard public url serves static assets", str(page)[:120])
        st, _ = web.get("/api/fs", headers={"Host": "ws1.app.example:8443",
                                            "Origin": "https://ws1.other.example:8443"})
        base.check(st == 403, "wildcard does not widen the origin scheme or domain")
        st, _ = web.get("/api/fs", headers={"Host": "ws1.app.example:8443",
                                            "Origin": "http://ws1.app.example:8443"})
        base.check(st == 403, "wildcard keeps requiring the declared scheme")
    finally:
        web.close()
        srv.close()


def test_chat_tools_and_pinned_session():
    ws = make_dir({"hello.txt": "hi there\n"})
    root = os.path.dirname(ws)
    srv = RuleServer({
        "check": [
            tool_call("read", {"path": "hello.txt"}),
            tool_call("bash", {"command": "pwd"}, "c2"),
            {"role": "assistant", "content": "final answer"},
        ],
    })
    web = Web(root, srv)
    try:
        st, created = web.create(ws)
        base.check(st == 200 and created.get("id") == "p1", "pane created", str(created))
        p = created["id"]
        st, status = web.op(p, "status")
        base.check(st == 200 and status.get("workspace") == os.path.realpath(ws),
                   "status reports the workspace", str(status))
        sid = status.get("session_id", "")
        base.check(bool(sid), "pinned session has an id", str(status))
        st, listing = web.get("/api/panes")
        row = next((r for r in listing.get("panes", []) if r.get("id") == p), {})
        base.check(row.get("session_id") == sid,
                   "pane list carries the session id for deep links", str(listing))
        st, tr = web.op(p, "transcript")
        base.check(st == 200 and tr.get("messages") == [], "fresh pane has an empty transcript", str(tr))

        events = []

        def read_events():
            events.extend(web.events_until(p, {"turn_end"}, timeout=15))

        t = threading.Thread(target=read_events)
        t.start()
        time.sleep(0.15)
        st, sent = web.send(p, "check")
        t.join(15)
        base.check(st == 200 and sent.get("queued") is True, "send queues the turn", str(sent))
        types = event_types(events)
        base.check("request" in types and "response_ready" in types, "engine events stream to SSE", str(types))
        base.check("text_delta" in types and "text_end" in types, "streamed text events arrive", str(types))
        base.check("tool_start" in types and "tool_end" in types, "tool events arrive", str(types))
        base.check("turn_end" in types, "turn_end arrives", str(types))
        ends = [e for e in events if e.get("type") == "tool_end"]
        read_end = [e for e in ends if e.get("name") == "read"]
        pwd_end = [e for e in ends if e.get("name") == "bash"]
        base.check(read_end and "hi there" in read_end[0].get("output", ""),
                   "read tool runs in the workspace directory", str(read_end))
        base.check(pwd_end and pwd_end[0].get("output", "").strip() == os.path.realpath(ws),
                   "bash tool runs in the workspace directory", str(pwd_end))

        st, tr = web.op(p, "transcript")
        msgs = tr.get("messages", [])
        roles = [m.get("role") for m in msgs]
        base.check(roles == ["user", "assistant", "tool", "assistant", "tool", "assistant"],
                   "transcript records the turn", str(roles))
        base.check(msgs[0].get("content") == "check" and msgs[-1].get("content") == "final answer",
                   "transcript keeps user and assistant text", str(msgs))
        base.check(any(m.get("role") == "tool" and "hi there" in m.get("content", "") for m in msgs),
                   "transcript keeps tool output", str(msgs))
        base.check(all(m.get("role") != "system" for m in msgs), "transcript hides the system prompt")
        base.check(msgs[1].get("tool_calls") and msgs[1]["tool_calls"][0]["function"]["name"] == "read",
                   "transcript keeps tool calls", str(msgs[1]))

        base.check(not os.path.exists(os.path.join(ws, ".soloua_sess.json")),
                   "pinned pane never writes the current-session pointer")
        sess_file = os.path.join(ws, ".soloua_sessions", sid + ".json")
        base.check(os.path.exists(sess_file), "pinned session is saved under .soloua_sessions", sess_file)
        with open(sess_file) as f:
            saved = json.load(f)
        base.check(saved.get("session_id") == sid and any(
            m.get("content") == "final answer" for m in saved.get("messages", [])),
            "session file holds the conversation", str(saved)[:200])

        st, listed = web.op(p, "resume")
        sessions = listed.get("sessions", [])
        base.check(st == 200 and len(sessions) == 1 and sessions[0].get("id") == sid,
                   "op resume lists the saved session", str(listed))
        st, bad = web.op(p, "no-such-op")
        base.check(st == 200 and bad.get("error") == "unknown op", "unknown op reports an error", str(bad))
    finally:
        web.close()
        srv.close()


def test_resume_new_and_attach_pane():
    ws = make_dir()
    root = os.path.dirname(ws)
    srv = RuleServer({
        "one": [{"role": "assistant", "content": "first reply"}],
        "two": [{"role": "assistant", "content": "second reply"}],
    })
    web = Web(root, srv)
    try:
        st, c1 = web.create(ws)
        base.check(st == 200, "first pane created", str(c1))
        st, sent, evs = web.send_turn(c1["id"], "one")
        base.check(st == 200 and sent.get("queued") is True and
                   any(e.get("type") == "turn_end" for e in evs),
                   "first turn ok", str(sent))
        _, status = web.op(c1["id"], "status")
        sid = status.get("session_id", "")
        base.check(bool(sid), "first session has an id")
        st, _ = web.post(f"/api/panes/{c1['id']}/close", {})
        base.check(st == 200, "pane closes")
        st, listing = web.get("/api/panes")
        base.check(st == 200 and listing.get("panes") == [], "closed pane is gone", str(listing))

        # Attach the saved session in a new pane.
        st, c2 = web.create(ws, session_id=sid)
        base.check(st == 200, "pane attaches to the saved session", str(c2))
        p2 = c2.get("id", "")
        _, status2 = web.op(p2, "status")
        base.check(status2.get("session_id") == sid, "attached pane keeps the session id", str(status2))
        st, tr = web.op(p2, "transcript")
        base.check(any(m.get("content") == "first reply" for m in tr.get("messages", [])),
                   "attached pane reloads the transcript", str(tr))
        st, sent, evs = web.send_turn(p2, "two")
        base.check(st == 200 and sent.get("queued") is True and
                   any(e.get("type") == "turn_end" for e in evs),
                   "second turn ok", str(sent))
        with open(os.path.join(ws, ".soloua_sessions", sid + ".json")) as f:
            saved = json.load(f)
        base.check(any(m.get("content") == "second reply" for m in saved.get("messages", [])),
                   "attached turn appends to the same session file", str(saved)[:200])
        base.check(not os.path.exists(os.path.join(ws, ".soloua_sess.json")),
                   "attach never creates the current-session pointer")

        # Starting a new session in the pane leaves the old file intact.
        st, cleared = web.op(p2, "clear")
        base.check(st == 200 and cleared.get("ok") is True, "op clear resets the pane session", str(cleared))
        _, status3 = web.op(p2, "status")
        sid3 = status3.get("session_id", "")
        base.check(sid3 and sid3 != sid, "clear mints a new session id", str(status3))
        st, tr3 = web.op(p2, "transcript")
        base.check(tr3.get("messages") == [], "cleared session has an empty transcript", str(tr3))
        # Resuming an older session inside the pane.
        st, resumed = web.op(p2, "resume", {"id": sid})
        base.check(st == 200 and resumed.get("resumed") is True, "op resume loads a session", str(resumed))
        st, tr4 = web.op(p2, "transcript")
        base.check(any(m.get("content") == "second reply" for m in tr4.get("messages", [])),
                   "resumed transcript has the old turn", str(tr4))

        # Attaching a missing session fails without leaving a pane behind.
        st, missing = web.create(ws, session_id="does-not-exist")
        base.check(st == 500 and "not found" in str(missing.get("error", "")),
                   "missing session fails the create", str(missing))
        st, listing = web.get("/api/panes")
        ids = [row.get("id") for row in listing.get("panes", [])]
        base.check(ids == [p2], "failed attach leaves no ghost pane", str(ids))
    finally:
        web.close()
        srv.close()


def test_parallel_panes():
    wa = make_dir({"a.txt": "AAA\n"})
    wb = make_dir({"b.txt": "BBB\n"})
    wc = make_dir()
    root = make_dir()
    # Move workspaces under one root so the picker root covers them.
    for d in (wa, wb, wc):
        parent = os.path.dirname(d)
        new = os.path.join(root, os.path.basename(d))
        shutil.move(d, new)
    wa, wb, wc = (os.path.join(root, os.path.basename(d)) for d in (wa, wb, wc))
    srv = RuleServer({
        "turn-A": [tool_call("read", {"path": "a.txt"}, "ca"), {"role": "assistant", "content": "doneA"}],
        "turn-B": [tool_call("read", {"path": "a.txt"}, "cb"), {"role": "assistant", "content": "doneB"}],
        "turn-B-ok": [],
        "turn-C1": [{"role": "assistant", "content": "reply C1"}],
        "turn-C2": [{"role": "assistant", "content": "reply C2"}],
    })
    web = Web(root, srv)
    try:
        _, pa = web.create(wa)
        _, pb = web.create(wb)
        _, pc1 = web.create(wc)
        _, pc2 = web.create(wc)
        pids = [pa["id"], pb["id"], pc1["id"], pc2["id"]]
        base.check(all(pids), "four panes created", str(pids))
        st, listing = web.get("/api/panes")
        base.check(len(listing.get("panes", [])) == 4, "broker lists all panes", str(listing))

        results = {}

        def run(pid, text):
            results[text] = web.send_turn(pid, text)

        threads = [
            threading.Thread(target=run, args=(pa["id"], "turn-A")),
            threading.Thread(target=run, args=(pb["id"], "turn-B")),
            threading.Thread(target=run, args=(pc1["id"], "turn-C1")),
            threading.Thread(target=run, args=(pc2["id"], "turn-C2")),
        ]
        for t in threads:
            t.start()
        for t in threads:
            t.join(20)
        base.check(all(v[0] == 200 and v[1].get("queued") is True and
                       any(e.get("type") == "turn_end" for e in v[2])
                       for v in results.values()),
                   "all parallel turns finish", str(results))

        # Workspace isolation: pane B cannot read pane A's file, A can.
        _, ta = web.op(pa["id"], "transcript")
        _, tb = web.op(pb["id"], "transcript")
        a_tools = [m.get("content", "") for m in ta.get("messages", []) if m.get("role") == "tool"]
        b_tools = [m.get("content", "") for m in tb.get("messages", []) if m.get("role") == "tool"]
        base.check(any("AAA" in c for c in a_tools), "pane A reads its own workspace", str(a_tools))
        base.check(all("AAA" not in c for c in b_tools), "pane B does not see workspace A", str(b_tools))
        base.check(any("doneB" == m.get("content") for m in tb.get("messages", []) if m.get("role") == "assistant"),
                   "pane B got its own reply", str(tb)[:300])

        # Two panes in one workspace keep separate pinned sessions.
        _, tc1 = web.op(pc1["id"], "transcript")
        _, tc2 = web.op(pc2["id"], "transcript")
        c1_text = json.dumps(tc1)
        c2_text = json.dumps(tc2)
        base.check("reply C1" in c1_text and "reply C2" not in c1_text,
                   "same-workspace pane 1 has only its own turn", c1_text[:200])
        base.check("reply C2" in c2_text and "reply C1" not in c2_text,
                   "same-workspace pane 2 has only its own turn", c2_text[:200])
        files = sorted(os.listdir(os.path.join(wc, ".soloua_sessions")))
        base.check(len(files) == 2, "same-workspace panes saved two session files", str(files))
        _, sc1 = web.op(pc1["id"], "status")
        _, sc2 = web.op(pc2["id"], "status")
        base.check(sc1.get("session_id") != sc2.get("session_id"),
                   "same-workspace panes have distinct session ids", f"{sc1.get('session_id')} {sc2.get('session_id')}")
        base.check(not os.path.exists(os.path.join(wc, ".soloua_sess.json")),
                   "parallel panes never write the current-session pointer")

        for pid in pids:
            st, _ = web.post(f"/api/panes/{pid}/close", {})
            base.check(st == 200, f"pane {pid} closes")
        st, listing = web.get("/api/panes")
        base.check(listing.get("panes") == [], "all panes closed", str(listing))
    finally:
        web.close()
        srv.close()


def test_cancel_running_turn():
    ws = make_dir()
    root = os.path.dirname(ws)
    srv = SlowServer()
    web = Web(root, srv)
    try:
        st, created = web.create(ws)
        base.check(st == 200, "pane created", str(created))
        p = created["id"]
        events = []

        def read_events():
            events.extend(web.events_until(p, {"turn_end"}, timeout=15))

        events_thread = threading.Thread(target=read_events)
        events_thread.start()
        time.sleep(0.15)
        result = {}

        def do_send():
            result["sent"] = web.send(p, "slow task")

        send_thread = threading.Thread(target=do_send)
        send_thread.start()
        time.sleep(0.5)
        st, canceled = web.post(f"/api/panes/{p}/cancel", {})
        base.check(st == 200 and canceled.get("ok") is True, "cancel accepted", str(canceled))
        send_thread.join(10)
        events_thread.join(10)
        sent = result.get("sent", (0, {}))
        base.check(sent[0] == 200 and sent[1].get("queued") is True,
                   "send accepts the queued turn", str(sent))
        notices = [e for e in events if e.get("type") == "notice"]
        base.check(any("interrupted" in n.get("text", "") for n in notices),
                   "interrupted notice streams over SSE", str(events and event_types(events)))
        turns = [e for e in events if e.get("type") == "turn_end"]
        base.check(turns and turns[0].get("status") == "interrupted",
                   "turn_end reports interrupted", str(turns))
        st, status = web.op(p, "status")
        base.check(st == 200 and status.get("workspace") == os.path.realpath(ws),
                   "pane survives a cancel", str(status))
    finally:
        web.close()
        srv.close()


def worker_children(pid):
    try:
        with open(f"/proc/{pid}/task/{pid}/children") as f:
            return [int(x) for x in f.read().split()]
    except OSError:
        return None


def test_dead_pane_request_fails_fast():
    ws = make_dir()
    root = os.path.dirname(ws)
    srv = RuleServer({})
    web = Web(root, srv)
    try:
        st, created = web.create(ws)
        base.check(st == 200, "pane created", str(created))
        p = created["id"]
        kids = worker_children(web.proc.pid)
        if kids is None:
            return  # /proc not available on this platform
        base.check(len(kids) == 1, "one engine worker spawned", str(kids))
        os.kill(kids[0], signal.SIGKILL)
        row = None
        deadline = time.time() + 5
        while time.time() < deadline:
            _, listing = web.get("/api/panes")
            row = next((r for r in listing.get("panes", []) if r.get("id") == p), None)
            if row and row.get("alive") is False:
                break
            time.sleep(0.05)
        base.check(row is not None and row.get("alive") is False,
                   "killed worker marks the pane dead", str(row))
        t0 = time.time()
        st, res = web.op(p, "status")
        elapsed = time.time() - t0
        base.check(st == 502 and "engine exited" in str(res.get("error", "")),
                   "request to a dead pane fails fast", f"{st} {res}")
        base.check(elapsed < 2, "dead pane request does not hang", str(elapsed))
        st, _ = web.post(f"/api/panes/{p}/close", {})
        base.check(st == 200, "dead pane can be closed", str(st))
        _, listing = web.get("/api/panes")
        base.check(listing.get("panes") == [], "closed dead pane is gone", str(listing))
    finally:
        web.close()
        srv.close()


def test_plugin_worker_route():
    # Plugin hooks re-exec argv[0] with --plugin-worker; the broker binary must
    # route that to the library instead of starting a server.
    p = subprocess.run([WEB, "--plugin-worker"], capture_output=True, text=True, timeout=10)
    base.check(p.returncode == 2 and "listening on" not in p.stdout,
               "plugin-worker mode is routed to libsoloua, not the broker",
               f"rc={p.returncode} out={p.stdout!r} err={p.stderr!r}")


def test_pane_ops_used_by_ui():
    ws = make_dir()
    root = os.path.dirname(ws)
    srv = RuleServer({})
    web = Web(root, srv)
    try:
        st, created = web.create(ws)
        base.check(st == 200, "pane created", str(created))
        p = created["id"]
        st, r = web.op(p, "model", {"set": "web-model"})
        base.check(st == 200 and r.get("model") == "web-model", "op model sets the model", str(r))
        st, r = web.op(p, "reasoning", {"set": "low"})
        base.check(st == 200 and r.get("reasoning") == "low", "op reasoning sets effort", str(r))
        st, r = web.op(p, "stream", {"set": "off"})
        base.check(st == 200 and r.get("stream") is False, "op stream toggles streaming", str(r))
        st, r = web.op(p, "temperature", {"set": "0.2"})
        base.check(st == 200 and abs(r.get("temperature", 0) - 0.2) < 1e-9, "op temperature sets value", str(r))
        st, r = web.op(p, "temperature", {"set": "nope"})
        base.check(st == 200 and "invalid" in str(r.get("error", "")), "bad temperature reports error", str(r))
        st, r = web.op(p, "api_key", {"set": "secret-key"})
        base.check(st == 200 and r.get("set") is True and r.get("length") == 10, "op api_key sets the key", str(r))
        st, r = web.op(p, "api_key", {})
        base.check(st == 200 and r.get("set") is True and "secret-key" not in json.dumps(r),
                   "op api_key never echoes the key", str(r))
        st, r = web.op(p, "model_ids", {"refresh": True})
        models = r.get("models", [])
        base.check(st == 200 and "mock/model" in models, "op model_ids fetches provider models", str(r))
        st, r = web.op(p, "context")
        base.check(st == 200 and r.get("window", 0) > 0 and r.get("estimated", -1) >= 0,
                   "op context reports the window", str(r))
        st, r = web.op(p, "usage")
        base.check(st == 200 and "none" in r, "op usage reports empty usage before any turn", str(r))
        st, r = web.op(p, "skills")
        base.check(st == 200 and isinstance(r.get("skills"), list), "op skills lists skills", str(r))
        st, r = web.op(p, "commands")
        base.check(st == 200 and isinstance(r.get("commands"), list), "op commands lists commands", str(r))
        st, status = web.op(p, "status")
        base.check(status.get("model") == "web-model" and status.get("stream") is False and
                   status.get("reasoning") == "low",
                   "status reflects runtime settings", str(status))
    finally:
        web.close()
        srv.close()



def test_sse_keepalive():
    ws = make_dir({})
    srv = RuleServer({})
    web = Web(os.path.dirname(ws), srv)
    try:
        st, created = web.create(ws)
        base.check(st == 200, "pane created for keepalive test", str(created))
        p = created["id"]
        conn = http.client.HTTPConnection("127.0.0.1", web.port, timeout=20)
        conn.request("GET", f"/api/panes/{p}/events?token={web.token}")
        r = conn.getresponse()
        base.check(r.status == 200, "SSE stream opens", str(r.status))
        saw_retry = False
        saw_ping = False
        deadline = time.time() + 18
        while time.time() < deadline and not saw_ping:
            line = r.readline()
            if not line:
                break
            text = line.decode(errors="replace").strip()
            if text.startswith("retry:"):
                saw_retry = True
            if text == ": ping":
                saw_ping = True
        conn.close()
        base.check(saw_retry, "SSE stream carries a retry hint")
        base.check(saw_ping, "SSE stream sends idle keepalive pings")
    finally:
        web.close()


def test_transcript_during_running_turn():
    old_session = json.dumps({"session_id": "s1", "name": "old",
                              "messages": [{"role": "user", "content": "hi"},
                                           {"role": "assistant", "content": "yo"}]})
    ws = make_dir({".soloua_sessions/s1.json": old_session})
    root = os.path.dirname(ws)
    srv = GatedStreamServer()
    web = Web(root, srv)
    try:
        st, created = web.create(ws)
        base.check(st == 200 and created.get("id"), "pane created for running-turn test", str(created))
        p = created["id"]
        st, status = web.op(p, "status")
        sid = status.get("session_id", "")
        base.check(st == 200 and bool(sid), "initial status exposes the session id", str(status))
        web.op(p, "context")

        events = []

        def read_delta():
            events.extend(web.events_until(p, {"text_delta"}, timeout=5))

        reader = threading.Thread(target=read_delta)
        reader.start()
        time.sleep(0.12)
        st, sent = web.send(p, "stream me")
        reader.join(5)
        base.check(st == 200 and sent.get("queued") is True, "streaming turn queued", str(sent))
        base.check(any(e.get("type") == "text_delta" for e in events),
                   "streaming turn emits a text delta", str(events))
        base.check(srv.httpd.partial_sent.is_set(), "mock provider is mid-stream")

        snap = {}

        def fetch_snapshot():
            t0 = time.time()
            snap["status"] = web.op(p, "status")
            snap["transcript"] = web.op(p, "transcript")
            snap["context"] = web.op(p, "context")
            snap["sessions"] = web.op(p, "resume")
            snap["elapsed"] = time.time() - t0

        ft = threading.Thread(target=fetch_snapshot)
        ft.start()
        ft.join(1.0)
        early = not ft.is_alive()
        srv.httpd.release.set()
        ft.join(5)
        base.check(early, "status/transcript/context/sessions return while the turn is running",
                   f"elapsed={snap.get('elapsed')} alive={ft.is_alive()}")
        st, stj = snap.get("status", (0, {}))
        base.check(st == 200 and stj.get("workspace") == os.path.realpath(ws) and
                   stj.get("session_id") == sid,
                   "busy status snapshot carries workspace and session", str(stj))
        st, tr = snap.get("transcript", (0, {}))
        msgs = tr.get("messages", [])
        base.check(st == 200 and tr.get("live") == "text",
                   "busy transcript snapshot reports live streaming", str(tr)[:300])
        base.check(any(m.get("role") == "user" and m.get("content") == "stream me" for m in msgs),
                   "busy transcript includes the in-flight user turn", str(msgs))
        base.check(any(m.get("role") == "assistant" and "partial " in (m.get("content") or "")
                       for m in msgs),
                   "busy transcript includes streamed partial reply", str(msgs))
        st, ctx = snap.get("context", (0, {}))
        base.check(st == 200 and isinstance(ctx, dict), "busy context snapshot returns JSON", str(ctx))
        st, sess = snap.get("sessions", (0, {}))
        ids = [r.get("id") for r in sess.get("sessions", [])] if isinstance(sess, dict) else []
        base.check(st == 200 and "s1" in ids,
                   "session list is served while the turn is running", str(sess))

        deadline = time.time() + 5
        final = None
        while time.time() < deadline:
            st, final = web.op(p, "transcript")
            msgs = final.get("messages", []) if isinstance(final, dict) else []
            if final.get("live") is None and any(
                    m.get("role") == "assistant" and m.get("content") == "partial answer"
                    for m in msgs):
                break
            time.sleep(0.05)
        base.check(isinstance(final, dict) and final.get("live") is None and
                   any(m.get("role") == "assistant" and m.get("content") == "partial answer"
                       for m in final.get("messages", [])),
                   "finished turn transcript comes from the worker", str(final)[:400])
    finally:
        srv.httpd.release.set()
        web.close()
        srv.close()


def test_send_images():
    png_b64 = ("iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAQAAAC1HAwCAAAAC0lEQVR42mNk"
               "YAAAAAYAAjCB0C8AAAAASUVORK5CYII=")
    ws = make_dir({})
    root = os.path.dirname(ws)
    srv = RuleServer({})
    web = Web(root, srv)
    try:
        st, created = web.create(ws)
        base.check(st == 200 and created.get("id"), "pane created for image test", str(created))
        p = created["id"]
        imgs = [{"mime_type": "image/png", "data": png_b64}]
        st, sent, evs = web.send_turn(p, "describe", images=imgs)
        base.check(st == 200 and sent.get("queued") is True, "image turn queued", str(sent))
        base.check(any(e.get("type") == "turn_end" for e in evs),
                   "image turn finishes", str(evs)[:200])
        um = [m for m in srv.requests[-1].get("messages", []) if m.get("role") == "user"][-1]
        content = um.get("content")
        base.check(isinstance(content, list) and content[0] == {"type": "text", "text": "describe"} and
                   content[1].get("type") == "image_url" and
                   content[1]["image_url"]["url"] == "data:image/png;base64," + png_b64,
                   "attached image reaches the provider as a content part", str(content)[:200])
        base.check("images" not in um, "stored images are stripped from the request", str(um)[:200])
        st, tr = web.op(p, "transcript")
        ums = [m for m in tr.get("messages", []) if m.get("role") == "user"]
        base.check(bool(ums) and ums[-1].get("images") == 1,
                   "transcript counts the attached image", str(tr)[:300])
        st, sid = web.op(p, "status")
        sess_file = os.path.join(ws, ".soloua_sessions", f"{sid.get('session_id')}.json")
        stored = json.load(open(sess_file))
        stored_imgs = [m for m in stored.get("messages", []) if m.get("role") == "user"][-1].get("images")
        base.check(stored_imgs and stored_imgs[0].get("data") == png_b64,
                   "attached image persists in the session", str(stored_imgs)[:120])

        # Empty text with an image alone is a valid turn.
        st, sent, evs = web.send_turn(p, "", images=imgs)
        um = [m for m in srv.requests[-1].get("messages", []) if m.get("role") == "user"][-1]
        base.check(st == 200 and isinstance(um.get("content"), list) and
                   all(part.get("type") == "image_url" for part in um["content"]),
                   "image-only turn sends just the image part", str(um)[:200])

        # Non-image attachments are ignored, leaving a plain text turn.
        st, sent, evs = web.send_turn(p, "plain", images=[{"mime_type": "text/plain", "data": "aGk="}])
        um = [m for m in srv.requests[-1].get("messages", []) if m.get("role") == "user"][-1]
        base.check(um.get("content") == "plain" and "images" not in um,
                   "non-image attachments are ignored", str(um)[:200])
    finally:
        web.close()
        srv.close()


def main():
    tests = [
        test_send_images,
        test_http_auth_fs_and_static,
        test_public_url_for_reverse_proxy,
        test_public_url_wildcards,
        test_sse_keepalive,
        test_chat_tools_and_pinned_session,
        test_resume_new_and_attach_pane,
        test_parallel_panes,
        test_cancel_running_turn,
        test_transcript_during_running_turn,
        test_dead_pane_request_fails_fast,
        test_pane_ops_used_by_ui,
        test_plugin_worker_route,
    ]
    filters = [a for a in sys.argv[2:] if a]
    for t in tests:
        if filters and not any(f in t.__name__ for f in filters):
            continue
        try:
            t()
        except Exception as ex:
            base.FAIL += 1
            print(f"FAIL: {t.__name__} raised {type(ex).__name__}: {ex}")
    print(f"{base.PASS} passed, {base.FAIL} failed")
    return 0 if base.FAIL == 0 else 1


if __name__ == "__main__":
    sys.exit(main())
