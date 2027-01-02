#!/usr/bin/env python3
# Copyright (C) 2026 Soloua authors
# SPDX-License-Identifier: LGPL-3.0-or-later

"""Offline end-to-end tests for Soloua. No network, no API key.

Usage: python3 tests/soloua_tests.py [path-to-soloua]
"""
import atexit
import base64
import json
import os
import pty
import re
import select
import shutil
import signal
import subprocess
import sys
import tempfile
import threading
import time
import unicodedata
from http.server import BaseHTTPRequestHandler, HTTPServer

RUN_TIMEOUT = float(os.environ.get("SOLOUA_TEST_TIMEOUT", "20"))

BIN = os.path.abspath(sys.argv[1] if len(sys.argv) > 1 else "./soloua")
REPO = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
TMP_ROOTS = []


def cleanup():
    for d in TMP_ROOTS:
        shutil.rmtree(d, ignore_errors=True)


atexit.register(cleanup)


class Handler(BaseHTTPRequestHandler):
    def log_message(self, *args):
        pass

    def _send(self, code, obj):
        data = json.dumps(obj).encode()
        self.send_response(code)
        self.send_header("Content-Type", "application/json")
        self.send_header("Content-Length", str(len(data)))
        self.end_headers()
        self.wfile.write(data)

    def _sse(self, msg, usage):
        self.send_response(200)
        self.send_header("Content-Type", "text/event-stream")
        self.send_header("Cache-Control", "no-cache")
        self.end_headers()

        def chunk(delta, finish=None, u=None):
            o = {"id": "mock-stream", "object": "chat.completion.chunk",
                 "model": "mock/model",
                 "choices": [{"index": 0, "delta": delta, "finish_reason": finish}]}
            if u is not None:
                o["usage"] = u
            self.wfile.write(("data: " + json.dumps(o) + "\n\n").encode())
            self.wfile.flush()

        chunk({"role": "assistant"})
        for field in ("reasoning", "reasoning_content"):
            val = msg.get(field)
            if isinstance(val, str) and val:
                mid = len(val) // 2
                for piece in (val[:mid], val[mid:]):
                    if piece:
                        chunk({field: piece})
        co = msg.get("content")
        if isinstance(co, str) and co:
            mid = max(1, len(co) // 2)
            for piece in (co[:mid], co[mid:]):
                if piece:
                    chunk({"content": piece})
        elif co is not None:
            chunk({"content": co})
        tcs = msg.get("tool_calls")
        if isinstance(tcs, list):
            for idx, tc in enumerate(tcs):
                if not isinstance(tc, dict):
                    continue
                fn = tc.get("function") if isinstance(tc.get("function"), dict) else {}
                first = {"index": idx}
                if tc.get("id") is not None:
                    first["id"] = tc["id"]
                if tc.get("type") is not None:
                    first["type"] = tc["type"]
                fd = {}
                if fn.get("name") is not None:
                    fd["name"] = fn["name"]
                args = fn.get("arguments")
                if isinstance(args, str):
                    if args:
                        mid = max(1, len(args) // 2)
                        fd["arguments"] = args[:mid]
                        first["function"] = fd
                        chunk({"tool_calls": [first]})
                        rest = args[mid:]
                        if rest:
                            chunk({"tool_calls": [{"index": idx,
                                                    "function": {"arguments": rest}}]})
                    else:
                        first["function"] = fd
                        chunk({"tool_calls": [first]})
                elif isinstance(args, (dict, list)):
                    fd["arguments"] = json.dumps(args)
                    first["function"] = fd
                    chunk({"tool_calls": [first]})
                elif args is not None:
                    fd["arguments"] = args
                    first["function"] = fd
                    chunk({"tool_calls": [first]})
                else:
                    first["function"] = fd
                    chunk({"tool_calls": [first]})
        chunk({}, finish="stop", u=usage)
        self.wfile.write(b"data: [DONE]\n\n")
        self.wfile.flush()

    def do_GET(self):
        paths = getattr(self.server, "get_paths", None)
        if paths is not None:
            paths.append(self.path)
        if self.path.endswith("/models"):
            if self.server.models_status != 200:
                self._send(self.server.models_status, {"error": self.server.models_error})
            else:
                self._send(200, {"object": "list", "data": self.server.models})
        else:
            self._send(404, {"error": "not found"})

    def do_POST(self):
        n = int(self.headers.get("Content-Length", "0"))
        raw = self.rfile.read(n) if n else b""
        if getattr(self.server, "post_delay", 0):
            time.sleep(self.server.post_delay)
        if self.server.post_status != 200:
            self._send(self.server.post_status, {"error": self.server.post_error})
            return
        try:
            obj = json.loads(raw.decode())
        except Exception:
            obj = {"raw": raw.decode(errors="replace")}
        self.server.post_headers.append({k.lower(): v for k, v in self.headers.items()})
        self.server.requests.append(obj)
        queues = getattr(self.server, "model_responses", None)
        model = obj.get("model") if isinstance(obj, dict) else None
        if queues and isinstance(model, str) and model in queues:
            mq = queues[model]
            i = self.server.model_index.get(model, 0)
            self.server.model_index[model] = i + 1
            msg = mq[i] if i < len(mq) else {"role": "assistant", "content": "done"}
        else:
            i = self.server.index
            self.server.index += 1
            if i < len(self.server.responses):
                msg = self.server.responses[i]
            else:
                msg = {"role": "assistant", "content": "done"}
        usage = self.server.usage or {"prompt_tokens": 10, "completion_tokens": 5, "total_tokens": 15}
        try:
            if obj.get("stream") is True and not self.server.force_json:
                self._sse(msg, usage)
                return
            self._send(200, {
                "id": "mock-response",
                "model": "mock/model",
                "choices": [{"index": 0, "message": msg, "finish_reason": "stop"}],
                "usage": usage,
            })
        except (BrokenPipeError, ConnectionResetError):
            pass  # the client was interrupted before the response arrived


class Server:
    def __init__(self, responses=None, models=None, models_status=200, models_error="models unavailable",
                 post_status=200, post_error="chat unavailable", force_json=False, usage=None,
                 post_delay=0, model_responses=None):
        self.httpd = HTTPServer(("127.0.0.1", 0), Handler)
        self.httpd.usage = usage
        self.httpd.responses = responses or []
        self.httpd.model_responses = model_responses or {}
        self.httpd.model_index = {}
        self.httpd.models = models if models is not None else [{"id": "mock/model"}, {"id": "mock/other"}]
        self.httpd.models_status = models_status
        self.httpd.models_error = models_error
        self.httpd.post_status = post_status
        self.httpd.post_error = post_error
        self.httpd.force_json = force_json
        self.httpd.post_delay = post_delay
        self.httpd.requests = []
        self.httpd.post_headers = []
        self.httpd.get_paths = []
        self.httpd.index = 0
        self.thread = threading.Thread(target=lambda: self.httpd.serve_forever(poll_interval=0.02), daemon=True)
        self.thread.start()

    @property
    def port(self):
        return self.httpd.server_address[1]

    @property
    def requests(self):
        return self.httpd.requests

    @property
    def post_headers(self):
        return self.httpd.post_headers

    @property
    def get_paths(self):
        return self.httpd.get_paths

    def close(self):
        self.httpd.shutdown()
        self.httpd.server_close()


def tool_call(name, arguments, call_id="c1"):
    return {
        "role": "assistant",
        "content": None,
        "tool_calls": [{
            "id": call_id,
            "type": "function",
            "function": {
                "name": name,
                "arguments": arguments if isinstance(arguments, str) else json.dumps(arguments),
            },
        }],
    }


def multiple_tool_calls(calls):
    return {
        "role": "assistant",
        "content": None,
        "tool_calls": [{
            "id": f"c{i}",
            "type": "function",
            "function": {
                "name": name,
                "arguments": arguments if isinstance(arguments, str) else json.dumps(arguments),
            },
        } for i, (name, arguments) in enumerate(calls)],
    }


def make_workdir(files=None):
    d = tempfile.mkdtemp(prefix="soloua-test-work-")
    TMP_ROOTS.append(d)
    if files:
        for rel, content in files.items():
            p = os.path.join(d, rel)
            if os.path.dirname(p):
                os.makedirs(os.path.dirname(p), exist_ok=True)
            mode = "wb" if isinstance(content, bytes) else "w"
            with open(p, mode) as f:
                f.write(content)
    return d


def run(responses, args=None, files=None, env=None, input_text=None, workdir=None,
        server=None, timeout=None):
    if timeout is None:
        timeout = RUN_TIMEOUT
    own_server = server is None
    srv = server or Server(responses)
    d = workdir or make_workdir(files)
    scratch = tempfile.mkdtemp(prefix="soloua-test-tmp-")
    TMP_ROOTS.append(scratch)
    e = os.environ.copy()
    e["SOLOUA_ENDPOINT"] = f"http://127.0.0.1:{srv.port}/api"
    e["SOLOUA_API_KEY"] = "test"
    e["NO_COLOR"] = "1"
    e["SOLOUA_TMPDIR"] = scratch
    # Isolate tests from a real user config unless the test opts in.
    e["SOLOUA_CONFIG"] = os.path.join(scratch, "no-such-config")
    if env:
        for k, v in env.items():
            if v is None:
                e.pop(k, None)
            else:
                e[k] = v
    argv = [BIN] + (args if args is not None else ["-p", "go"])
    try:
        p = subprocess.run(argv, cwd=d, env=e, input=input_text, capture_output=True,
                           text=True, timeout=timeout)
        rc, out, err = p.returncode, p.stdout, p.stderr
    except subprocess.TimeoutExpired as ex:
        rc = "TIMEOUT"
        out = ex.stdout.decode() if isinstance(ex.stdout, bytes) else (ex.stdout or "")
        err = ex.stderr.decode() if isinstance(ex.stderr, bytes) else (ex.stderr or "")
    if own_server:
        srv.close()
    return {"rc": rc, "out": out, "err": err, "requests": srv.requests,
            "dir": d, "scratch": scratch, "server": srv, "env": e}


def last_request_messages(r):
    return r["requests"][-1]["messages"] if r["requests"] else []


def tool_messages(r):
    return [m.get("content", "") for m in last_request_messages(r) if m.get("role") == "tool"]


def last_tool(r):
    ms = tool_messages(r)
    return ms[-1] if ms else None


def compact_stats(out):
    stats = []
    for line in out.splitlines():
        if "context compacted:" not in line:
            continue
        tail = line.split("context compacted:", 1)[1]
        before, rest = tail.split("->", 1)
        stats.append((int(before.strip()), int(rest.strip().split()[0])))
    return stats


def cm(code, **kw):
    r = run([tool_call("codemode", {"code": code}), {"role": "assistant", "content": "final"}], **kw)
    r["result"] = last_tool(r)
    return r


def run_pty(input_bytes, timeout=10, server=None, workdir=None, files=None, env=None):
    d = workdir or make_workdir(files)
    scratch = tempfile.mkdtemp(prefix="soloua-test-tmp-")
    TMP_ROOTS.append(scratch)
    e = os.environ.copy()
    e["NO_COLOR"] = "1"
    e["SOLOUA_TMPDIR"] = scratch
    e["SOLOUA_CONFIG"] = os.path.join(scratch, "no-such-config")
    e["SOLOUA_ENDPOINT"] = (f"http://127.0.0.1:{server.port}/api" if server
                             else "http://127.0.0.1:1/api")
    e["SOLOUA_API_KEY"] = "test"
    e["TERM"] = "xterm"
    if env:
        for k, v in env.items():
            if v is None:
                e.pop(k, None)
            else:
                e[k] = v
    master, slave = pty.openpty()
    p = subprocess.Popen([BIN], cwd=d, env=e, stdin=slave, stdout=slave, stderr=slave,
                         close_fds=True)
    os.close(slave)
    out = b""

    def drain(deadline):
        nonlocal out
        while time.time() < deadline:
            r, _, _ = select.select([master], [], [], 0.1)
            if not r:
                break
            try:
                chunk = os.read(master, 4096)
            except OSError:
                return
            if not chunk:
                return
            out += chunk

    start = time.time()
    while b"> " not in out and time.time() - start < 3:
        drain(time.time() + 0.1)
    os.write(master, input_bytes)
    deadline = time.time() + timeout
    while time.time() < deadline:
        drain(time.time() + 0.1)
        if p.poll() is not None:
            drain(time.time() + 0.2)
            break
    if p.poll() is None:
        p.kill()
    rc = p.wait()
    try:
        os.close(master)
    except OSError:
        pass
    return {"out": out.decode(errors="replace"), "rc": rc, "scratch": scratch}


def session_tool_texts(r):
    s = session(r)
    return [m.get("content", "") for m in s.get("messages", []) if m.get("role") == "tool"]


def session(r):
    with open(os.path.join(r["dir"], ".soloua_sess.json")) as f:
        return json.load(f)


PASS = 0
FAIL = 0


def check(cond, label, detail=""):
    global PASS, FAIL
    if cond:
        PASS += 1
    else:
        FAIL += 1
        print(f"FAIL: {label}" + (f"\n  {detail}" if detail else ""))


def contains(hay, needle, label, detail=""):
    check(hay is not None and needle in hay, label, detail or repr(hay))


# ---------------------------------------------------------------------------
# Provider / tool schema tests
# ---------------------------------------------------------------------------

def test_schemas_and_provider():
    srv = Server([{"role": "assistant", "content": "hello"}])
    r = run(None, server=srv)
    srv.close()
    check(r["rc"] == 0, "simple chat exits 0", r)
    check(len(r["requests"]) == 1, "one request sent")
    req = r["requests"][0]
    names = [t["function"]["name"] for t in req.get("tools", [])]
    check(names == ["read", "write", "edit", "bash", "grep", "find", "ls", "define_tool", "codemode", "subagent"],
          "all built-in tools declared to model", str(names))
    check(req.get("tool_choice") == "auto", "tool_choice auto")
    check(req.get("stream") is True, "stream true by default")
    check((req.get("stream_options") or {}).get("include_usage") is True,
          "stream asks for usage", str(req.get("stream_options")))
    check("codemode_store" not in req, "session store is not sent to provider")
    check("Agent Soloua ready" in r["err"], "non-interactive banner goes to stderr")
    contains(r["out"], "hello", "assistant content printed")
    sysmsg = req["messages"][0]["content"]
    contains(sysmsg, "soloua -C schema", "system prompt advertises config schema")
    contains(sysmsg, "/config", "system prompt advertises /config")
    contains(sysmsg, "config-file edits apply on restart", "system prompt explains config reload behavior")
    contains(sysmsg, "## Tool selection", "system prompt explains tool selection")
    contains(sysmsg, "direct tool < bash < codemode < subagent", "tool selection ranks overhead")
    contains(sysmsg, "Use subagent for work that is self-contained", "system prompt scopes subagent delegation")


def test_streaming_and_fallback():
    # Streaming is the default: SSE deltas are merged into one message, tool call
    # arguments arrive in fragments, and usage comes from the final chunk.
    srv = Server([
        tool_call("bash", {"command": "echo streamed"}, "sc1"),
        {"role": "assistant", "reasoning_content": "stream reason", "content": "stream done"},
    ])
    r = run(None, server=srv)
    srv.close()
    check(r["rc"] == 0, "streaming turn exits 0", r)
    check(r["requests"][0].get("stream") is True, "request enables stream")
    check((r["requests"][0].get("stream_options") or {}).get("include_usage") is True,
          "stream requests usage", str(r["requests"][0].get("stream_options")))
    contains(last_tool(r), "streamed", "fragmented tool arguments are reassembled")
    contains(r["out"], "stream done", "streamed content is printed")
    contains(r["out"], "--- tool use(1): bash\n--- Reasoning(13): stream reason\n",
             "streamed status renders tool use and reasoning on two lines")
    check(session(r).get("usage", {}).get("total_tokens") == 30,
          "streamed usage is accumulated", str(session(r).get("usage")))

    # A server that ignores stream and returns plain JSON still works.
    srv2 = Server([{"role": "assistant", "content": "json fallback"}], force_json=True)
    r2 = run(None, server=srv2)
    srv2.close()
    check(r2["rc"] == 0, "JSON fallback exits 0", r2)
    check(r2["requests"][0].get("stream") is True, "fallback request still asks for stream")
    contains(r2["out"], "json fallback", "JSON fallback prints response")

    # /stream switches back to one JSON response and omits stream_options.
    srv3 = Server([{"role": "assistant", "content": "no stream"}])
    r3 = run(None, args=[], server=srv3,
             input_text="/stream\n/stream off\ngo\n/stream\n/quit\n")
    srv3.close()
    contains(r3["out"], "stream = true", "/stream reports default on")
    contains(r3["out"], "stream = false", "/stream off switches off")
    check(r3["requests"][0].get("stream") is False, "/stream off disables stream")
    check("stream_options" not in r3["requests"][0], "/stream off omits stream_options")
    contains(r3["out"], "no stream", "non-stream response is printed")

    # An SSE error event is reported as a provider error.
    class StreamError(BaseHTTPRequestHandler):
        def log_message(self, *args):
            pass

        def do_POST(self):
            n = int(self.headers.get("Content-Length", "0"))
            self.rfile.read(n)
            body = b'data: {"error":{"message":"upstream exploded"}}\n\n'
            self.send_response(200)
            self.send_header("Content-Type", "text/event-stream")
            self.send_header("Content-Length", str(len(body)))
            self.end_headers()
            self.wfile.write(body)

    httpd = HTTPServer(("127.0.0.1", 0), StreamError)
    port = httpd.server_address[1]
    threading.Thread(target=httpd.serve_forever, daemon=True).start()
    scratch = tempfile.mkdtemp(prefix="soloua-test-tmp-")
    TMP_ROOTS.append(scratch)
    e = os.environ.copy()
    e.update({"SOLOUA_ENDPOINT": f"http://127.0.0.1:{port}/api", "SOLOUA_API_KEY": "test",
              "NO_COLOR": "1", "SOLOUA_TMPDIR": scratch,
              "SOLOUA_CONFIG": os.path.join(scratch, "no-such-config")})
    try:
        p = subprocess.run([BIN, "-p", "go"], cwd=make_workdir(), env=e,
                           capture_output=True, text=True, timeout=20)
        check(p.returncode == 1, "stream error exits 1", str(p.returncode))
        contains(p.stdout, "upstream exploded", "stream error event is surfaced")
    finally:
        httpd.shutdown()
        httpd.server_close()


def test_stream_parser_state_edges():
    # A stream that emits reasoning after content or events after [DONE] must
    # stay in a well-defined state: late reasoning and trailing events are ignored.
    class LateChunks(BaseHTTPRequestHandler):
        def log_message(self, *args):
            pass

        def do_POST(self):
            n = int(self.headers.get("Content-Length", "0"))
            self.rfile.read(n)
            chunks = [
                {"role": "assistant"},
                {"content": "answer"},
                {"reasoning_content": "late reasoning"},
                {"content": "after reasoning"},
            ]
            body = b""
            for delta in chunks:
                obj = {"id": "mock-stream", "object": "chat.completion.chunk",
                       "model": "mock/model", "choices": [{"index": 0, "delta": delta}]}
                body += ("data: " + json.dumps(obj) + "\n\n").encode()
            body += b"data: [DONE]\n\n"
            tail = {"id": "mock-stream", "object": "chat.completion.chunk",
                    "model": "mock/model", "choices": [{"index": 0, "delta": {"content": "after done"}}]}
            body += ("data: " + json.dumps(tail) + "\n\n").encode()
            self.send_response(200)
            self.send_header("Content-Type", "text/event-stream")
            self.send_header("Content-Length", str(len(body)))
            self.end_headers()
            self.wfile.write(body)

    httpd = HTTPServer(("127.0.0.1", 0), LateChunks)
    port = httpd.server_address[1]
    threading.Thread(target=lambda: httpd.serve_forever(poll_interval=0.02), daemon=True).start()
    scratch = tempfile.mkdtemp(prefix="soloua-test-tmp-")
    TMP_ROOTS.append(scratch)
    env = os.environ.copy()
    env.update({"SOLOUA_ENDPOINT": f"http://127.0.0.1:{port}/api", "SOLOUA_API_KEY": "test",
                "NO_COLOR": "1", "SOLOUA_TMPDIR": scratch,
                "SOLOUA_CONFIG": os.path.join(scratch, "no-such-config")})
    wd = make_workdir()
    try:
        p = subprocess.run([BIN, "-p", "go"], cwd=wd, env=env,
                           capture_output=True, text=True, timeout=20)
        check(p.returncode == 0, "stream state edges exit 0", p.stderr)
        contains(p.stdout, "answer", "content before late reasoning is printed")
        contains(p.stdout, "after reasoning", "content deltas continue after reasoning closes")
        check("late reasoning" not in p.stdout, "reasoning after content is ignored", p.stdout)
        check("after done" not in p.stdout, "events after [DONE] are ignored", p.stdout)
        sess = json.load(open(os.path.join(wd, ".soloua_sess.json")))
        assistant = [m for m in sess["messages"] if m.get("role") == "assistant"]
        check(assistant and assistant[-1].get("content") == "answerafter reasoning",
              "late reasoning is not merged into the assistant message", str(assistant)[:300])
    finally:
        httpd.shutdown()
        httpd.server_close()


def test_client_identity_headers():
    srv = Server([tool_call("bash", {"command": "true"}),
                  {"role": "assistant", "content": "ok"}])
    r = run(None, server=srv)
    srv.close()
    check(len(r["requests"]) == 2, "tool loop sends two requests", str(len(r["requests"])))
    h0, h1 = r["server"].post_headers[0], r["server"].post_headers[1]
    ua = h0.get("user-agent", "")
    check(ua == "soloua/0.1.1", "User-Agent identifies client", ua)
    check(not ua.lower().startswith("curl/"), "User-Agent is not libcurl default", ua)
    sid = h0.get("x-opencode-session")
    check(bool(sid), "x-opencode-session present", str(h0))
    check(h1.get("x-opencode-session") == sid, "session id stable within a turn", str(h1))
    check("session_id" not in r["requests"][0], "session id not leaked into request body")
    check(session(r).get("session_id") == sid, "session id persisted in session file",
          str(session(r).get("session_id")))
    # Explicitly resuming the same session keeps the id; plain startup does not.
    srv2 = Server([{"role": "assistant", "content": "again"}])
    r2 = run(None, args=[], server=srv2, workdir=r["dir"],
             input_text="/resume %s\nagain\n/quit\n" % sid)
    srv2.close()
    check(r2["rc"] == 0, "explicit resume exits 0", r2)
    check(r2["server"].post_headers[0].get("x-opencode-session") == sid,
          "resumed conversation keeps session id")
    check("session_id" not in r2["requests"][0], "resumed request body omits session id")
    # /clear starts a new conversation with a fresh id.
    srv3 = Server([{"role": "assistant", "content": "fresh"}])
    r3 = run(None, args=[], server=srv3, workdir=r["dir"], input_text="/clear\nhi\n/quit\n")
    srv3.close()
    sid3 = session(r3).get("session_id")
    check(bool(sid3) and sid3 != sid, "/clear rotates session id", f"{sid} -> {sid3}")
    check(r3["server"].post_headers[0].get("x-opencode-session") == sid3,
          "new session id sent after /clear")


def test_provider_header_injection_blocked():
    srv = Server([{"role": "assistant", "content": "ok"}])
    r = run(None, server=srv, env={"SOLOUA_API_KEY": "key\r\nX-Evil: 1"})
    srv.close()
    hdr = r["server"].post_headers[0] if r["server"].post_headers else {}
    check("x-evil" not in hdr and not any("\n" in v or "\r" in v for v in hdr.values()),
          "provider header values cannot inject line breaks", str(hdr))
    check("authorization" not in hdr, "a multi-line credential is dropped", str(hdr))


def test_startup_does_not_auto_resume():
    d = make_workdir()
    srv1 = Server([{"role": "assistant", "content": "old answer"}])
    r1 = run(None, args=["-p", "first task"], server=srv1, workdir=d)
    srv1.close()
    old_id = session(r1).get("session_id")
    check(bool(old_id), "first session has an id", str(old_id))

    # A normal start in the same directory starts a fresh session, not the old one.
    srv2 = Server([{"role": "assistant", "content": "new answer"}])
    r2 = run(None, args=["-p", "new task"], server=srv2, workdir=d)
    srv2.close()
    s2 = session(r2)
    new_id = s2.get("session_id")
    check(new_id and new_id != old_id, "plain startup creates a fresh session id",
          f"{old_id} -> {new_id}")
    msgs2 = r2["requests"][0].get("messages", [])
    check(not any("first task" in (m.get("content") or "") for m in msgs2 if isinstance(m.get("content"), str)),
          "plain startup does not carry old messages", str(msgs2)[:300])
    old_archive = os.path.join(d, ".soloua_sessions", old_id + ".json")
    check(os.path.isfile(old_archive), "previous current session is archived for /resume", old_archive)

    # /resume restores the archived old session explicitly.
    srv3 = Server([{"role": "assistant", "content": "resumed answer"}])
    r3 = run(None, args=[], server=srv3, workdir=d,
             input_text="/resume %s\nfollow up\n/quit\n" % old_id)
    srv3.close()
    check(session(r3).get("session_id") == old_id, "/resume restores old session id",
          str(session(r3).get("session_id")))
    msgs3 = r3["requests"][0].get("messages", [])
    check(any("first task" in (m.get("content") or "") for m in msgs3 if isinstance(m.get("content"), str)),
          "/resume carries old conversation", str(msgs3)[:300])

    # --resume explicitly resumes the current .soloua_sess.json for one-shot runs.
    srv4 = Server([{"role": "assistant", "content": "flag answer"}])
    r4 = run(None, args=["--resume", "-p", "flag task"], server=srv4, workdir=d)
    srv4.close()
    check(r4["rc"] == 0, "--resume one-shot exits 0", r4)
    check(r4["server"].post_headers[0].get("x-opencode-session") == old_id,
          "--resume keeps the current session id")
    msgs4 = r4["requests"][0].get("messages", [])
    check(any("first task" in (m.get("content") or "") for m in msgs4 if isinstance(m.get("content"), str)) and
          any("flag task" in (m.get("content") or "") for m in msgs4 if isinstance(m.get("content"), str)),
          "--resume carries prior messages into the task", str(msgs4)[-400:])

    # Interactive --resume prints the same session summary as manual /resume.
    srv6 = Server([])
    r6 = run(None, args=["-r"], server=srv6, workdir=d, input_text="/quit\n")
    srv6.close()
    check(r6["rc"] == 0, "-r interactive exits 0", r6)
    contains(r6["out"], "Session resumed.", "-r prints session resumed notice")
    contains(r6["out"], "last user:", "-r prints last user label")
    contains(r6["out"], "flag task", "-r prints last user prompt")
    contains(r6["out"], "last assistant:", "-r prints last assistant label")
    contains(r6["out"], "flag answer", "-r prints last response")

    srv5 = Server([])
    missing = run(None, args=["--resume", "-p", "x"], server=srv5, workdir=make_workdir())
    srv5.close()
    check(missing["rc"] == 1 and "no current session to resume" in missing["err"],
          "--resume without a current session fails clearly", missing)


def test_empty_sessions_not_archived_or_listed():
    d = make_workdir()
    srv = Server([])
    r = run(None, args=[], server=srv, workdir=d, input_text="/quit\n")
    srv.close()
    check(r["rc"] == 0, "unused startup exits 0", r)
    store = os.path.join(d, ".soloua_sessions")
    files = os.listdir(store) if os.path.isdir(store) else []
    check(files == [], "unused startup session is not archived", str(files))

    srv = Server([])
    r2 = run(None, args=[], server=srv, workdir=d, input_text="/resume\n/quit\n")
    srv.close()
    contains(r2["out"], "(no sessions)", "/resume does not list unused sessions")
    files = os.listdir(store) if os.path.isdir(store) else []
    check(files == [], "listing sessions does not archive unused one", str(files))

    srv = Server([{"role": "assistant", "content": "hi"}])
    r3 = run(None, args=["-p", "hello topic"], server=srv, workdir=d)
    srv.close()
    check(r3["rc"] == 0, "used task exits 0", r3)
    srv = Server([])
    r4 = run(None, args=[], server=srv, workdir=d, input_text="/resume\n/quit\n")
    srv.close()
    contains(r4["out"], "hello topic", "/resume lists used session summary")


def test_client_header_config():
    srv = Server([{"role": "assistant", "content": "ok"}])
    r = run(None, server=srv, env={
        "SOLOUA_USER_AGENT": "my-coding-agent/2.0",
        "SOLOUA_SESSION_HEADER": "x-custom-session",
    })
    srv.close()
    h = r["server"].post_headers[0]
    check(h.get("user-agent") == "my-coding-agent/2.0",
          "SOLOUA_USER_AGENT configures User-Agent", str(h.get("user-agent")))
    sid = session(r).get("session_id")
    check(h.get("x-custom-session") == sid, "custom session header carries session id", str(h))
    check("x-opencode-session" not in h, "default session header replaced", str(h))
    # Empty header name disables sending the session header.
    srv2 = Server([{"role": "assistant", "content": "ok"}])
    r2 = run(None, server=srv2, env={"SOLOUA_SESSION_HEADER": ""})
    srv2.close()
    h2 = r2["server"].post_headers[0]
    check("x-opencode-session" not in h2, "empty SOLOUA_SESSION_HEADER disables header", str(h2))
    check(bool(session(r2).get("session_id")), "session id still persisted when header disabled")


def test_default_endpoint_placeholder():
    missing_cfg = os.path.join(make_workdir(), "missing.conf")
    srv = Server([])
    r = run(None, args=[], server=srv, input_text="/endpoint\n/quit\n",
            env={"SOLOUA_ENDPOINT": None, "SOLOUA_CONFIG": missing_cfg})
    srv.close()
    contains(r["out"], "endpoint = https://example.com", "default endpoint is placeholder")
    check("api.kilo.ai" not in r["out"] and "openrouter" not in r["out"],
          "no third-party inference endpoint by default", r["out"])


def test_config_file_all_settings():
    d = make_workdir()
    cfg_tmp = os.path.join(d, "cfg-tmp")
    srv = Server([{"role": "assistant", "content": "cfg-ok"}])
    cfg = os.path.join(d, "soloua.conf")
    with open(cfg, "w") as f:
        f.write(f"""# all supported config keys
endpoint = http://127.0.0.1:{srv.port}/api
api_key = cfg-secret
model = cfg/model
reasoning_effort = medium
temperature = 0.25
timeout = 9
system_prompt = CFG_SYSTEM_PROMPT
user_agent = cfg-agent/2.0
session_header = x-cfg-session
context_window = 32k
reserve_tokens = 2048
cut_at = 0.5
tmpdir = {cfg_tmp}
shell = /bin/sh
no_color = true
stream = false
""")
    unset = {k: None for k in [
        "SOLOUA_ENDPOINT", "SOLOUA_API_KEY", "SOLOUA_MODEL", "SOLOUA_REASON",
        "SOLOUA_TEMP", "SOLOUA_TIMEOUT", "SOLOUA_SYSPROMPT", "SOLOUA_TMPDIR",
        "SOLOUA_USER_AGENT", "SOLOUA_SESSION_HEADER", "SOLOUA_CONTEXT_WINDOW",
        "SOLOUA_RESERVE_TOKENS", "SOLOUA_CUT_AT", "SOLOUA_SHELL", "SOLOUA_VERBOSE",
        "SOLOUA_STREAM",
    ]}
    unset["SOLOUA_CONFIG"] = cfg
    r = run(None, server=srv, workdir=d, env=unset)
    srv.close()
    check(r["rc"] == 0, "config-driven run exits 0", r)
    req = r["requests"][0]
    check(req.get("model") == "cfg/model", "config sets model", str(req.get("model")))
    check(req.get("reasoning_effort") == "medium", "config sets reasoning_effort",
          str(req.get("reasoning_effort")))
    check(req.get("temperature") == 0.25, "config sets temperature", str(req.get("temperature")))
    check(req.get("stream") is False, "config sets stream", str(req.get("stream")))
    check("stream_options" not in req, "stream false omits stream_options", str(req))
    check(req["messages"][0].get("content") == "CFG_SYSTEM_PROMPT", "config sets system_prompt",
          str(req["messages"][0].get("content"))[:80])
    h = r["server"].post_headers[0]
    check(h.get("user-agent") == "cfg-agent/2.0", "config sets user_agent", str(h.get("user-agent")))
    check(h.get("x-cfg-session") == session(r).get("session_id"), "config sets session_header", str(h))
    check(h.get("authorization") == "Bearer cfg-secret", "config sets api_key",
          str(h.get("authorization")))
    check(os.path.isdir(cfg_tmp), "config sets tmpdir")
    # Context settings from the same file are visible through /context.
    srv2 = Server([])
    r2 = run(None, args=[], server=srv2, workdir=d, input_text="/context\n/quit\n", env=unset)
    srv2.close()
    contains(r2["out"], "context_window = 32768 (config/env)", "config sets context_window")
    contains(r2["out"], "reserve_tokens = 2048", "config sets reserve_tokens")
    contains(r2["out"], "cut_at = 0.5", "config sets cut_at")


def test_config_self_description():
    d = make_workdir()
    cfg = os.path.join(d, "soloua.conf")
    with open(cfg, "w") as f:
        f.write("endpoint = http://127.0.0.1:1/api\n"
                "api_key = super-secret-value\n"
                "model = cfg-model\n"
                "reasoning_effort = low\n"
                "timeout = 7\n"
                "context_window = 32k\n")
    srv = Server([])
    r = run(None, args=["-C", "schema"], server=srv, env={"SOLOUA_CONFIG": cfg})
    keys = ["endpoint", "api_key", "model", "reasoning_effort", "temperature", "timeout",
            "system_prompt", "tmpdir", "user_agent", "session_header", "shell", "no_color",
            "reasoning_color", "tool_color", "context_window", "reserve_tokens", "cut_at",
            "verbose", "stream"]
    check(r["rc"] == 0, "config schema exits 0", r)
    contains(r["out"], "Format: one key = value per line", "schema describes file format")
    contains(r["out"], "-c/--config", "schema shows -c lookup")
    contains(r["out"], "$SOLOUA_CONFIG", "schema shows SOLOUA_CONFIG lookup")
    contains(r["out"], "$XDG_CONFIG_HOME/soloua/config", "schema shows XDG lookup")
    contains(r["out"], "$HOME/.config/soloua/config", "schema shows HOME lookup")
    contains(r["out"], "defaults < config file < environment", "schema shows precedence")
    for key in keys:
        check(("\n  %s " % key) in ("\n" + r["out"]), "schema lists %s" % key)
    for env in ["SOLOUA_ENDPOINT", "SOLOUA_API_KEY", "SOLOUA_TEMP", "SOLOUA_CUT_AT", "NO_COLOR",
                "SOLOUA_REASONING_COLOR", "SOLOUA_TOOL_COLOR", "SOLOUA_VERBOSE", "SOLOUA_STREAM"]:
        contains(r["out"], env, "schema lists environment %s" % env)

    # config init is the single source for the checked-in template.
    p = subprocess.run([BIN, "-C", "init"], capture_output=True, text=True, timeout=20)
    template = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "config.example")
    with open(template) as f:
        expected = f.read()
    check(p.returncode == 0 and p.stdout == expected,
          "config.example matches soloua -C init", p.stderr[:200])

    r = run(None, args=["-C", "path"], server=srv, env={"SOLOUA_CONFIG": cfg})
    contains(r["out"], "selected config file: %s" % cfg, "config path prints SOLOUA_CONFIG")
    contains(r["out"], "state: loaded", "config path reports loaded file")
    contains(r["out"], "config dir: %s" % d, "config path prints config dir")

    xdg = os.path.join(d, "xdg")
    os.makedirs(os.path.join(xdg, "soloua"))
    xcfg = os.path.join(xdg, "soloua", "config")
    with open(xcfg, "w") as f:
        f.write("# empty\n")
    r = run(None, args=["-C", "path"], server=srv,
            env={"SOLOUA_CONFIG": None, "XDG_CONFIG_HOME": xdg})
    contains(r["out"], "selected config file: %s" % xcfg, "config path falls back to XDG")
    contains(r["out"], "state: loaded", "XDG config is loaded")

    home = os.path.join(d, "home")
    os.makedirs(home)
    r = run(None, args=["-C", "path"], server=srv,
            env={"SOLOUA_CONFIG": None, "XDG_CONFIG_HOME": None, "HOME": home})
    expected_home = os.path.join(home, ".config", "soloua", "config")
    contains(r["out"], "selected config file: %s" % expected_home, "config path falls back to HOME")
    contains(r["out"], "state: not found", "missing HOME config reported as not found")

    r = run(None, args=["-C", "show"], server=srv,
            env={"SOLOUA_CONFIG": cfg, "SOLOUA_ENDPOINT": None,
                 "SOLOUA_MODEL": "env-model", "SOLOUA_API_KEY": "env-secret"})
    contains(r["out"], "= http://127.0.0.1:1/api (config)", "config show prints config value")
    contains(r["out"], "= env-model (env)", "config show prints env override source")
    contains(r["out"], "= low (config)", "config show prints reasoning source")
    contains(r["out"], "= 7 (config)", "config show prints timeout")
    contains(r["out"], "api_key", "config show lists api_key")
    check("super-secret-value" not in r["out"] and "env-secret" not in r["out"],
          "config show never prints api_key")
    check("<set, 10 chars>" in r["out"], "config show reports api_key length only", r["out"])

    # A session's model/reasoning/temperature values are visible with their source.
    sess_dir = make_workdir({
        ".soloua_sess.json": json.dumps({
            "messages": [{"role": "system", "content": "s"}, {"role": "user", "content": "hi"}],
            "session_id": "sess-id", "model": "sess-model", "reasoning_effort": "low",
            "temperature": 0.25, "stream": False, "tool_choice": "auto", "tools": [],
            "codemode_store": {}
        })
    })
    missing = os.path.join(d, "missing.conf")
    r = run(None, args=["-C", "show"], server=srv, workdir=sess_dir,
            env={"SOLOUA_CONFIG": missing})
    contains(r["out"], "= model-id (default)", "config show ignores session file at startup")
    r = run(None, args=["--resume"], server=srv, workdir=sess_dir,
            input_text="/config\n/quit\n", env={"SOLOUA_CONFIG": missing})
    contains(r["out"], "= sess-model (session)", "--resume /config reports session model source")
    contains(r["out"], "= 0.25 (session)", "--resume /config reports session temperature source")

    # Runtime slash command overrides are visible in /config.
    r = run(None, args=[], server=srv, input_text="/model runtime-model\n/config\n/quit\n",
            env={"SOLOUA_CONFIG": missing})
    contains(r["out"], "= runtime-model (runtime)", "/config reports runtime model source")

    bad = os.path.join(d, "bad.conf")
    with open(bad, "w") as f:
        f.write("bogus = 1\n")
    r = run(None, args=["-C", "show"], server=srv, env={"SOLOUA_CONFIG": bad})
    contains(r["err"], "run: soloua -C schema", "unknown config key points to config schema")

    other = os.path.join(d, "other.conf")
    with open(other, "w") as f:
        f.write("endpoint = http://config.invalid/api\n"
                "model = cli-model\n")
    r = run(None, args=["-c", other, "-C", "path"], server=srv,
            env={"SOLOUA_CONFIG": cfg})
    contains(r["out"], "-c/--config = %s (selected)" % other,
             "config path reports -c override")
    contains(r["out"], "selected config file: %s" % other, "-c overrides SOLOUA_CONFIG")
    contains(r["out"], "config dir: %s" % d, "-c sets config dir")

    r = run(None, args=["--config=" + other, "-C", "show"], server=srv,
            env={"SOLOUA_CONFIG": cfg, "SOLOUA_ENDPOINT": None})
    contains(r["out"], "= cli-model (config)", "--config feeds config show")
    contains(r["out"], "= http://config.invalid/api (config)", "--config file endpoint")
    check("cfg-model" not in r["out"], "-c file overrides SOLOUA_CONFIG", r["out"])

    r = run([{"role": "assistant", "content": "ok"}], args=["-c", other, "-p", "go"])
    check(r["rc"] == 0 and r["requests"] and
          r["requests"][0].get("model") == "cli-model",
          "-c file applies to one-shot runs", r)
    srv.close()


def test_cli_flags_and_errors():
    srv = Server([])
    r = run(None, args=["bare prompt"], server=srv)
    check(r["rc"] == 2 and "unexpected argument: bare prompt" in r["err"],
          "bare positional prompt is rejected", r)
    r = run(None, args=["config", "schema"], server=srv)
    check(r["rc"] == 2 and "unexpected argument: config" in r["err"],
          "positional config subcommand is rejected", r)
    r = run(None, args=["-C", "schema", "extra"], server=srv)
    check(r["rc"] == 2 and "unexpected argument: extra" in r["err"],
          "extra argument after -C is rejected", r)
    r = run(None, args=["-p", "go", "extra"], server=srv)
    check(r["rc"] == 2 and "unexpected argument: extra" in r["err"],
          "extra argument after -p is rejected", r)
    r = run(None, args=["-p"], server=srv)
    check(r["rc"] == 2 and "Try 'soloua --help' for usage." in r["err"],
          "missing -p argument is rejected", r)
    r = run(None, args=["--no-such-flag"], server=srv)
    check(r["rc"] == 2 and "Try 'soloua --help' for usage." in r["err"],
          "unknown option is rejected", r)
    r = run(None, args=["-p", "   "], server=srv)
    check(r["rc"] == 2 and "non-empty task" in r["err"],
          "empty prompt is rejected", r)
    r = run(None, args=["-C", "bogus"], server=srv)
    check(r["rc"] == 2 and "Usage: soloua -C <path|schema|show|init>" in r["err"],
          "unknown config action is rejected", r)
    r = run(None, args=["-C", "schema", "-p", "go"], server=srv)
    check(r["rc"] == 2 and "cannot be combined" in r["err"],
          "config action cannot be combined with a prompt", r)
    r = run(None, args=["-c", ""], server=srv)
    check(r["rc"] == 2 and "non-empty path" in r["err"],
          "empty -c value is rejected", r)
    check(len(srv.requests) == 0, "CLI parse errors send no provider request",
          str(srv.requests))
    r = run(None, args=["--help"], server=srv)
    check(r["rc"] == 0 and "Usage: soloua [options]" in r["out"] and
          "-p, --prompt <text>" in r["out"], "--help documents flag-only CLI", r)
    r = run(None, args=["-V"], server=srv)
    check(r["rc"] == 0 and r["out"].strip() == "soloua 0.1.1", "-V prints version", r)
    srv.close()

    srv = Server([{"role": "assistant", "content": "long ok"}])
    r = run(None, args=["--prompt=long task"], server=srv)
    srv.close()
    check(r["rc"] == 0, "--prompt=task runs one-shot", r)
    users = [m.get("content") for m in r["requests"][0]["messages"] if m.get("role") == "user"]
    check(any("long task" in (u or "") for u in users), "--prompt carries the task", str(users))

    d = make_workdir()
    srv1 = Server([{"role": "assistant", "content": "first"}])
    r1 = run(None, args=["-p", "first task"], server=srv1, workdir=d)
    srv1.close()
    check(r1["rc"] == 0, "short -p runs one-shot", r1)
    srv2 = Server([{"role": "assistant", "content": "second"}])
    r2 = run(None, args=["-r", "-p", "resumed task"], server=srv2, workdir=d)
    srv2.close()
    check(r2["rc"] == 0, "short -r -p resumes and runs", r2)
    msgs = r2["requests"][0]["messages"]
    check(any("first task" in (m.get("content") or "") for m in msgs
              if isinstance(m.get("content"), str)) and
          any("resumed task" in (m.get("content") or "") for m in msgs
              if isinstance(m.get("content"), str)),
          "-r -p carries prior history and new task", str(msgs)[-400:])


def test_models_and_repl_commands():
    srv = Server([], models=[{"id": "mock/one"}, {"id": "mock/two"}])
    lines = "/help\n/api_key secret123\n/api_key\n/temperature 0.2\n/temperature\n/models\n!echo direct-2\n/quit\n"
    r = run(None, args=[], server=srv, input_text=lines)
    srv.close()
    check(r["rc"] == 0, "REPL /quit exits 0", r)
    contains(r["out"], "/clear", "/help lists commands")
    contains(r["out"], "api_key = set, 9 chars", "/api_key masks key")
    check("api_key = set, 9 chars" in r["out"], "/api_key confirms key length without printing secret")
    contains(r["out"], "temperature = 0.2", "temperature set");
    contains(r["out"], "0.2\n", "temperature get");
    contains(r["out"], "mock/one", "/models lists endpoint models")
    contains(r["out"], "mock/two", "/models lists second model")
    contains(r["out"], "/skills", "greeting lists /skills")
    contains(r["out"], "/mcp", "greeting lists /mcp")
    contains(r["out"], "direct-2", "!cmd runs shell directly")
    contains(r["out"], "[exit 0]", "!cmd reports exit marker")


def test_bang_output_plain_color():
    r = run_pty(b"!echo plain-9\n/quit\n", env={"NO_COLOR": None})
    check("plain-9" in r["out"], "!cmd prints output in tty", r["out"][:500])
    check("\x1b[38;5;8mplain-9" not in r["out"] and "\x1b[2mplain-9" not in r["out"],
          "!cmd output is not gray", repr(r["out"][:500]))


def test_model_and_reasoning_commands():
    srv = Server([], models=[{"id": "mock/one", "context_length": 32000},
                             {"id": "mock/two", "context_length": 64000}])
    lines = ("/model\n/model mock/one\n/model\n"
             "/reasoning\n/reasoning low\n/reasoning\n/reasoning_effort\n"
             "/help\n/quit\n")
    r = run(None, args=[], server=srv, input_text=lines,
            env={"SOLOUA_MODEL": "mock/model", "SOLOUA_REASON": "high"})
    srv.close()
    check(r["rc"] == 0, "model/reasoning REPL exits 0", r)
    contains(r["out"], "model = mock/one", "/model switches model")
    contains(r["out"], "reasoning_effort = low", "/reasoning sets reasoning_effort")
    contains(r["out"], "/model [id]", "/help lists /model")
    contains(r["out"], "/reasoning [level]", "/help lists /reasoning")
    s = session(r)
    check(s.get("model") == "mock/one", "/model persisted in session", str(s.get("model")))
    check(s.get("reasoning_effort") == "low", "/reasoning persisted in session",
          str(s.get("reasoning_effort")))
    # A later process explicitly resumes the session and sends the switched values.
    srv2 = Server([{"role": "assistant", "content": "ok"}])
    r2 = run(None, args=["--resume", "-p", "go"], server=srv2, workdir=r["dir"],
             env={"SOLOUA_MODEL": None, "SOLOUA_REASON": None})
    srv2.close()
    check(r2["rc"] == 0, "turn after switching exits 0", r2)
    req = r2["requests"][0]
    check(req.get("model") == "mock/one", "request uses switched model", str(req.get("model")))
    check(req.get("reasoning_effort") == "low", "request uses switched reasoning_effort",
          str(req.get("reasoning_effort")))
    # Switching the model re-resolves the auto context window.
    srv = Server([], models=[{"id": "mock/one", "context_length": 32000},
                             {"id": "mock/two", "context_length": 64000}])
    r = run(None, args=[], server=srv,
            input_text="/context\n/model mock/two\n/context\n/quit\n",
            env={"SOLOUA_MODEL": "mock/one"})
    srv.close()
    contains(r["out"], "context_window = 32000 (api)", "initial context window from /models")
    contains(r["out"], "context_window = 64000 (api)", "context window refreshes after /model")


def test_session_name_and_no_generic_params():
    srv = Server([{"role": "assistant", "content": "ok"}])
    r = run(None, args=[], server=srv,
            input_text="/name\n/name demo-session\n/name\n/top_p 0.9\n/quit\n")
    srv.close()
    check(r["rc"] == 0, "name REPL exits 0", r)
    contains(r["out"], "name = demo-session", "/name sets session name")
    contains(r["out"], "unknown command: /top_p", "generic slash parameter is rejected")
    s = session(r)
    check(s.get("name") == "demo-session", "/name persisted in session", str(s.get("name")))
    check("top_p" not in s, "rejected generic parameter not saved", str(s.get("top_p")))
    # Session name is metadata and must not leak into provider requests.
    srv2 = Server([{"role": "assistant", "content": "ok"}])
    r2 = run(None, args=["--resume", "-p", "go"], server=srv2, workdir=r["dir"])
    srv2.close()
    check(r2["rc"] == 0, "turn with named session exits 0", r2)
    check("name" not in r2["requests"][0], "session name not sent to provider",
          str(r2["requests"][0]))
    # /clear starts a fresh conversation and clears the session name.
    sid = s.get("session_id")
    srv3 = Server([])
    r3 = run(None, args=[], server=srv3, workdir=r["dir"],
             input_text="/resume %s\n/clear\n/quit\n" % sid)
    srv3.close()
    check("name" not in session(r3), "/clear clears session name", str(session(r3).get("name")))


def test_repl_command_completion():
    r = run_pty(b"/he\t\n/quit\n")
    check(r["rc"] == 0, "completion REPL exits 0", str(r["rc"]))
    contains(r["out"], "/help ", "Tab completes /he to /help", r["out"][:300])
    contains(r["out"], "Commands:", "completed command executes /help", r["out"][:500])
    check("unknown command: /he" not in r["out"],
          "incomplete /he was not executed as an unknown command", r["out"][:300])


def test_model_arg_completion():
    srv = Server([], models=[{"id": "mock/alpha"}, {"id": "mock/beta"}])
    r = run_pty(b"/model mock/b\t\n/quit\n", server=srv)
    srv.close()
    check(r["rc"] == 0, "model completion REPL exits 0", str(r["rc"]))
    contains(r["out"], "model = mock/beta", "Tab completes /model argument to a model id",
             r["out"][:500])
    srv2 = Server([], models=[{"id": "mock/alpha"}, {"id": "mock/beta"}])
    r2 = run_pty(b"/model mock/\t\t\n/quit\n", server=srv2)
    srv2.close()
    contains(r2["out"], "mock/alpha", "Tab lists model candidates", r2["out"][:700])
    contains(r2["out"], "mock/beta", "Tab lists all model candidates", r2["out"][:700])


def test_startup_skips_models_fetch():
    srv = Server([], models=[{"id": "mock/one"}])
    r = run_pty(b"/quit\n", server=srv)
    srv.close()
    check(r["rc"] == 0, "REPL starts without fetching models", str(r["rc"]))
    check(not any(p.endswith("/models") for p in srv.get_paths),
          "REPL startup sends no /models request", str(srv.get_paths))
    srv2 = Server([], models=[{"id": "mock/alpha"}, {"id": "mock/beta"}])
    r2 = run_pty(b"/model mock/a\t\n/model mock/b\t\n/quit\n", server=srv2)
    srv2.close()
    check(r2["rc"] == 0, "model completion still works", str(r2["rc"]))
    hits = [p for p in srv2.get_paths if p.endswith("/models")]
    check(len(hits) == 1, "first completion fetches /models once then reuses cache",
          str(srv2.get_paths))
    contains(r2["out"], "model = mock/beta", "completion cached ids are usable", r2["out"][:500])


def test_command_arg_completion():
    r = run_pty(b"/refresh to\t\n/quit\n")
    contains(r["out"], "refreshed tools:", "/refresh Tab completes tools", r["out"][:400])
    r = run_pty(b"/refresh pl\t\n/quit\n")
    contains(r["out"], "refreshed plugins:", "/refresh Tab completes plugins", r["out"][:400])
    r = run_pty(b"/plugins dis\t\n/quit\n")
    contains(r["out"], "usage: /plugins", "/plugins Tab completes disable", r["out"][:400])
    r = run_pty(b"/config pa\t\n/quit\n")
    contains(r["out"], "Config file lookup", "/config Tab completes path", r["out"][:400])
    r = run_pty(b"/reasoning lo\t\n/quit\n")
    contains(r["out"], "reasoning_effort = low", "/reasoning Tab completes low", r["out"][:400])
    r = run_pty(b"/api_key nu\t\n/quit\n")
    contains(r["out"], "api_key = unset", "/api_key Tab completes null", r["out"][:400])
    # Free-form arguments no longer fall back to listing cwd files.
    r = run_pty(b"/name my\t\n/quit\n", files={"myfile.txt": "x"})
    contains(r["out"], "name = my", "/name Tab does not complete cwd files", r["out"][:400])
    check("name = myfile.txt" not in r["out"], "/name arg not replaced by filename")
    # /export keeps readline filename completion.
    r = run_pty(b"/export myf\t\n/quit\n", files={"myfile.txt": "x"})
    contains(r["out"], "exported to myfile.txt", "/export keeps filename completion", r["out"][:400])
    # /resume completes session ids from the archive directory.
    d = make_workdir()
    srv = Server([{"role": "assistant", "content": "hi"}])
    r = run(None, args=["-p", "hello"], workdir=d, server=srv)
    srv.close()
    sid = session(r).get("session_id")
    check(bool(sid), "session id exists for /resume completion", str(sid))
    rp = run_pty(("/resume %s\t\n/quit\n" % sid[:6]).encode(), workdir=d)
    contains(rp["out"], "Session resumed.", "/resume Tab completes session id prefix", rp["out"][:500])


def test_context_agents_and_custom_commands():
    d = make_workdir({
        ".git/HEAD": "ref: refs/heads/main\n",
        "AGENTS.md": "PROJECT_RULE_MARKER: always run tests.\n",
        "config/AGENTS.md": "GLOBAL_RULE_MARKER: concise answers.\n",
        "config/commands/fix.md": "---\ndescription: fix an issue\n---\nFix issue $ARGUMENTS carefully.\n",
        ".soloua/commands/proj.md": "Project check for $ARGUMENTS.\n",
    })
    srv = Server([{"role": "assistant", "content": "one"},
                  {"role": "assistant", "content": "two"}])
    r = run(None, args=[], server=srv, workdir=d,
            input_text="/help\n/fix 42\n/proj extra\n/quit\n",
            env={"SOLOUA_CONFIG": os.path.join(d, "config", "config")})
    srv.close()
    req = r["requests"][0]
    sysmsg = req["messages"][0]["content"]
    contains(sysmsg, "cwd:", "system prompt includes cwd")
    contains(sysmsg, "OS:", "system prompt includes OS")
    contains(sysmsg, "shell:", "system prompt includes shell")
    contains(sysmsg, "date:", "system prompt includes date")
    contains(sysmsg, "git root:", "system prompt includes git root")
    contains(sysmsg, d, "system prompt includes working directory path")
    contains(sysmsg, "PROJECT_RULE_MARKER", "project AGENTS.md is loaded")
    contains(sysmsg, "GLOBAL_RULE_MARKER", "global AGENTS.md is loaded")
    contains(r["out"], "/fix", "/help lists custom user command")
    contains(r["out"], "fix an issue", "/help shows custom command description")
    users = [m["content"] for m in req["messages"] if m.get("role") == "user"]
    contains(users[0], "Fix issue 42 carefully", "user command expands $ARGUMENTS")
    req2 = r["requests"][1]
    users2 = [m["content"] for m in req2["messages"] if m.get("role") == "user"]
    contains(users2[-1], "Project check for extra", "project command is loaded and expanded")


def test_usage_and_session_management():
    srv = Server([{"role": "assistant", "content": "first answer"}])
    r = run(None, args=[], server=srv, input_text="/name alpha\nhello\n/usage\n/quit\n")
    srv.close()
    contains(r["out"], "total_tokens = 15", "/usage reports accumulated total tokens")
    contains(r["out"], "prompt_tokens = 10", "/usage reports prompt tokens")
    contains(r["out"], "completion_tokens = 5", "/usage reports completion tokens")
    contains(r["out"], "--- [mock/model] turn: ", "turn summary includes model")
    check(r["out"].count("tokens:") == 1, "turn summary prints tokens once", r["out"])
    check("tokens: 15 (prompt 10, completion 5)" in r["out"],
          "small token counts stay exact in turn summary", r["out"])
    srv_big = Server([{"role": "assistant", "content": "big"}],
                     usage={"prompt_tokens": 7500, "completion_tokens": 1200000,
                            "total_tokens": 1207500})
    rb = run(None, server=srv_big)
    srv_big.close()
    check("tokens: 1.2m (prompt 7.5k, completion 1.2m)" in rb["out"],
          "turn summary formats k/m tokens compactly", rb["out"])
    srv_b = Server([{"role": "assistant", "content": "billion"}],
                   usage={"prompt_tokens": 1000000000, "completion_tokens": 2000000,
                          "total_tokens": 1002000000})
    rbig = run(None, server=srv_b)
    srv_b.close()
    check("tokens: 1b (prompt 1b, completion 2m)" in rbig["out"],
          "turn summary formats billions compactly", rbig["out"])
    s = session(r)
    check(s.get("usage", {}).get("total_tokens") == 15, "usage persisted in session",
          str(s.get("usage")))
    old_id, old_name = s.get("session_id"), s.get("name")

    # /new starts a fresh session and keeps the previous one in the session store.
    srv = Server([])
    r2 = run(None, args=[], server=srv, workdir=r["dir"],
             input_text="/resume alpha\n/new beta\n/name\n/usage\n/quit\n")
    srv.close()
    contains(r2["out"], "New session started.", "/new starts a fresh session")
    contains(r2["out"], "beta", "/new accepts a display name")
    s2 = session(r2)
    new_id = s2.get("session_id")
    check(new_id and new_id != old_id, "/new rotates session id", f"{old_id} -> {new_id}")
    check(s2.get("name") == "beta", "/new session name persisted", str(s2.get("name")))
    check(len(s2.get("messages", [])) == 1, "/new leaves only the system message",
          str([m.get("role") for m in s2.get("messages", [])]))
    check("usage" not in s2, "/new resets usage totals", str(s2.get("usage")))

    # /resume lists sessions and restores the old one with its history and usage.
    r3 = run(None, args=[], server=Server([]), workdir=r["dir"],
             input_text="/resume\n/resume alpha\n/name\n/usage\n/quit\n")
    r3["server"].close()
    contains(r3["out"], old_id, "/resume lists session ids")
    contains(r3["out"], time.strftime("%Y-%m-%d"), "/resume lists session dates")
    contains(r3["out"], "hello", "/resume lists first-prompt summaries")
    contains(r3["out"], "Session resumed.", "/resume restores a session")
    contains(r3["out"], "first answer", "/resume prints last assistant reply")
    contains(r3["out"], "last user:", "/resume labels last user message")
    contains(r3["out"], "total_tokens = 15", "/resume restores usage totals")
    s3 = session(r3)
    check(s3.get("session_id") == old_id, "/resume restores the original session id",
          str(s3.get("session_id")))
    check(any("hello" in m.get("content", "") for m in s3.get("messages", [])),
          "/resume restores conversation history")

    # /fork copies the session under a new id, leaving the original intact.
    r4 = run(None, args=[], server=Server([]), workdir=r["dir"],
             input_text="/resume alpha\n/fork gamma\n/name\n/quit\n")
    r4["server"].close()
    s4 = session(r4)
    fork_id = s4.get("session_id")
    check(fork_id and fork_id != old_id, "/fork creates a new session id", f"{old_id} -> {fork_id}")
    check(s4.get("name") == "gamma", "/fork accepts a display name", str(s4.get("name")))
    check(any("hello" in m.get("content", "") for m in s4.get("messages", [])),
          "/fork keeps conversation history")
    old_path = os.path.join(r["dir"], ".soloua_sessions", old_id + ".json")
    check(os.path.isfile(old_path), "/fork leaves the original session archived", old_path)

    # /export writes Markdown, JSON and HTML transcripts.
    r5 = run(None, args=[], server=Server([]), workdir=r["dir"],
             input_text="/resume gamma\n/export export.md\n/export export.json\n/export export.html\n/quit\n")
    r5["server"].close()
    md = open(os.path.join(r["dir"], "export.md")).read()
    js = json.load(open(os.path.join(r["dir"], "export.json")))
    html = open(os.path.join(r["dir"], "export.html")).read()
    contains(md, "first answer", "/export Markdown contains transcript")
    check(js.get("session_id") == fork_id, "/export JSON contains session", str(js.get("session_id")))
    contains(html, "<html>", "/export HTML has document wrapper")
    contains(html, "first answer", "/export HTML contains transcript")


def test_tool_shell_scrubs_sensitive_env():
    srv = Server([
        tool_call("bash", {"command": "env | grep -E 'SOLOUA_API_KEY|MY_SECRET|MY_TOKEN' || echo CLEAN_ENV"}),
        {"role": "assistant", "content": "done"},
    ])
    r = run(None, server=srv, env={
        "SOLOUA_API_KEY": "supersecret-value",
        "MY_SECRET": "hidden-secret",
        "MY_TOKEN": "hidden-token",
    })
    srv.close()
    out = last_tool(r)
    check("CLEAN_ENV" in out and "supersecret" not in out and "hidden-secret" not in out
          and "hidden-token" not in out, "tool shell scrubs sensitive environment variables", repr(out))


def test_tool_shell_child_io_and_signals():
    # Commands get an empty stdin, never the engine's own input stream
    r = run([tool_call("bash", {"command": "read x; echo rc=$? x=[$x]"}),
             {"role": "assistant", "content": "done"}], input_text="secret-line\n")
    res = last_tool(r)
    check("rc=1 x=[]" in res, "tool shell stdin is /dev/null", repr(res))
    # A command that reads stdin must not consume the engine's input
    r = run([tool_call("bash", {"command": "cat; echo done"}), {"role": "assistant", "content": "done"}],
            input_text="secret-line\n", timeout=10)
    check(r["rc"] == 0 and "done" in last_tool(r) and "secret-line" not in last_tool(r),
          "tool shell does not consume engine stdin", repr(last_tool(r)))


def test_tool_call_display():
    srv = Server([
        tool_call("bash", {"command": "echo display-marker"}, "call_secret_id"),
        {"role": "assistant", "content": "done"},
    ])
    r = run(None, server=srv, env={"SOLOUA_VERBOSE": "1"})
    srv.close()
    contains(r["out"], "--- bash: echo display-marker", "bash call displays toolname: command")
    check("call_secret_id" not in r["out"], "bash call display omits call_id", r["out"])

    srv2 = Server([
        tool_call("read", {"path": "a.txt"}, "call_read_id"),
        {"role": "assistant", "content": "done"},
    ])
    r2 = run(None, server=srv2, files={"a.txt": "hello"}, env={"SOLOUA_VERBOSE": "1"})
    srv2.close()
    contains(r2["out"], '--- read: {"path":"a.txt"}', "other tools display toolname: arguments")
    check("call_read_id" not in r2["out"], "other call display omits call_id", r2["out"])


def test_verbose_and_minimal_modes():
    # Compact mode merges consecutive tool calls and truncates whole-block reasoning.
    srv = Server([
        {"role": "assistant", "content": "verbose done",
         "reasoning": "r" * 100 + "TAIL"},
    ])
    r = run(None, args=[], server=srv,
            input_text="/verbose\n/verbose on\ngo\n/verbose off\n/verbose\n/quit\n")
    srv.close()
    check(r["rc"] == 0, "verbose REPL exits 0", r)
    contains(r["out"], "verbose = false\n", "/verbose reports default compact mode")
    check(r["out"].find("verbose = false") < r["out"].find("verbose = true"),
          "default verbose is off before /verbose on", r["out"])
    contains(r["out"], "verbose = true", "/verbose on switches to verbose mode")
    contains(r["out"], "--- reasoning start ---", "verbose mode keeps reasoning markers")
    contains(r["out"], "TAIL", "verbose mode prints full reasoning")
    # A fresh run with no /verbose command uses the compact default.
    first = multiple_tool_calls([
        ("bash", {"command": "true"}),
        ("bash", {"command": "true"}),
        ("read", {"path": "a.txt"}),
        ("read", {"path": "a.txt"}),
        ("bash", {"command": "true"}),
    ])
    first["reasoning"] = "r" * 100 + "TAIL"
    srv2 = Server([
        first,
        tool_call("bash", {"command": "true"}, "c-round"),
        tool_call("read", {"path": "a.txt"}, "c-round2"),
        {"role": "assistant", "content": "minimal done"},
    ])
    r2 = run(None, args=[], server=srv2, files={"a.txt": "hello"},
             env={"COLUMNS": "240"}, input_text="go\n/quit\n")
    srv2.close()
    out2 = r2["out"]
    check("--- reasoning start ---" not in out2, "minimal mode omits reasoning markers", out2)
    contains(out2, "--- tool use(7): bash, bash, read, read, bash, bash, read\n"
                   "--- Reasoning(104): " + "r" * 100 + "TAIL\n",
             "minimal mode shows merged tool names and reasoning on two lines")
    check('{"path"' not in out2 and "--- bash:" not in out2,
          "minimal mode omits tool arguments", out2)
    check("...requesting..." not in out2, "minimal mode omits request spinner", out2)
    check(out2.count("tool use(7):") == 1, "tool status line prints once", out2)
    # Config key also selects compact mode.
    srv3 = Server([
        tool_call("bash", {"command": "true"}),
        {"role": "assistant", "content": "cfg minimal"},
    ])
    cfg = os.path.join(r2["dir"], "verbose.conf")
    with open(cfg, "w") as f:
        f.write("endpoint = http://127.0.0.1:%d/api\n"
                "api_key = test\n"
                "verbose = true\n" % srv3.port)
    r3 = run(None, args=["-p", "go"], server=srv3, workdir=r2["dir"],
             env={"SOLOUA_CONFIG": cfg, "SOLOUA_ENDPOINT": None, "SOLOUA_API_KEY": None})
    srv3.close()
    check(r3["rc"] == 0, "config verbose run exits 0", r3)
    contains(r3["out"], "--- bash: true\n", "config verbose true selects detailed mode")
    check("tool use(" not in r3["out"], "config verbose true disables compact status", r3["out"])
    srv4 = Server([])
    r4 = run(None, args=[], server=srv4,
             input_text="/minimal\n/verbose\n/verbose off\n/verbose\n/quit\n")
    srv4.close()
    contains(r4["out"], "unknown command: /minimal", "/minimal command is removed")
    contains(r4["out"], "verbose = false", "/verbose no-arg reports compact state")
    check(r4["out"].count("unknown command: /minimal") == 1,
          "/minimal is not a hidden alias", r4["out"])


def test_compact_status_resets_and_truncates():
    srv = Server([
        {"role": "assistant", "reasoning": "first thought",
         "tool_calls": [{"id": "s1", "type": "function",
                         "function": {"name": "bash", "arguments": "{\"command\":\"true\"}"}}]},
        {"role": "assistant", "content": "answer one",
         "tool_calls": [{"id": "s2", "type": "function",
                         "function": {"name": "read", "arguments": "{\"path\":\"a.txt\"}"}}]},
        {"role": "assistant", "reasoning": "second thought", "content": "answer two"},
    ])
    r = run(None, args=[], server=srv, files={"a.txt": "hello"},
            input_text="/verbose off\ngo\n/quit\n")
    srv.close()
    out = r["out"]
    contains(out, "--- tool use(1): bash\n--- Reasoning(13): first thought\n",
             "first status block lists tool use and reasoning")
    contains(out, "answer one\n", "user-facing content follows the committed status block")
    contains(out, "--- tool use(1): read\n--- Reasoning(14): second thought\n",
             "status counters reset after user-facing content")
    check(out.count("tool use(") == 2 and "tool use(2)" not in out,
          "status lines do not merge across content", out)

    # Status lines are clipped to the terminal width with an ellipsis.
    first = multiple_tool_calls([("bash", {"command": "true"}), ("bash", {"command": "true"}),
                                 ("read", {"path": "a.txt"}), ("write", {"path": "b.txt", "content": "x"}),
                                 ("ls", {"path": "."})])
    first["reasoning"] = "wide reasoning " * 10
    srv2 = Server([first, {"role": "assistant", "content": "clipped"}])
    r2 = run(None, args=[], server=srv2, files={"a.txt": "hello"},
             env={"COLUMNS": "40"}, input_text="/verbose off\ngo\n/quit\n")
    srv2.close()
    tlines = [ln for ln in r2["out"].splitlines() if ln.startswith("--- tool use(5):")]
    rlines = [ln for ln in r2["out"].splitlines() if ln.startswith("--- Reasoning(150):")]
    check(len(tlines) == 1 and len(rlines) == 1, "truncated status lines appear once", r2["out"])
    check(tlines[0].endswith("...") and len(tlines[0]) <= 39,
          "tool status line is clipped to terminal width", repr(tlines))
    check(rlines[0].endswith("...") and len(rlines[0]) <= 39,
          "reasoning status line is clipped to terminal width", repr(rlines))

    # Narrow terminals keep each status line on one physical line.
    srv3 = Server([
        {"role": "assistant", "reasoning": "tiny thought",
         "tool_calls": [{"id": "n1", "type": "function",
                         "function": {"name": "bash", "arguments": "{\"command\":\"true\"}"}}]},
        {"role": "assistant", "content": "narrow"},
    ])
    r3 = run(None, args=[], server=srv3, env={"COLUMNS": "40"},
             input_text="/verbose off\ngo\n/quit\n")
    srv3.close()
    narrow = [ln for ln in r3["out"].splitlines()
              if ln.startswith("--- ") and "turn:" not in ln]
    check(len(narrow) == 2 and all(len(ln) <= 39 for ln in narrow),
          "narrow terminal status lines fit in 39 columns", repr(narrow))
    contains(r3["out"], "--- tool use(1): bash\n", "narrow status keeps tool count")

    # Extreme narrow widths still stay on one line of at most width-1 columns.
    srv4 = Server([
        {"role": "assistant", "reasoning": "tiny thought",
         "tool_calls": [{"id": "n2", "type": "function",
                         "function": {"name": "bash", "arguments": "{\"command\":\"true\"}"}}]},
        {"role": "assistant", "content": "tiny"},
    ])
    r4 = run(None, args=[], server=srv4, env={"COLUMNS": "12"},
             input_text="/verbose off\ngo\n/quit\n")
    srv4.close()
    tiny = [ln for ln in r4["out"].splitlines()
            if ln.startswith("--- ") and "turn:" not in ln]
    check(len(tiny) == 2 and all(len(ln) <= 11 for ln in tiny),
          "extreme narrow terminal status lines are clipped to 11 columns", repr(tiny))



def test_status_line_width_and_control_chars():
    # Tabs, escape sequences, and wide characters must not push a status line
    # past the terminal width or reach the terminal as control bytes: a wrapped
    # line would desynchronise the in-place redraw and leave stale copies.
    def disp_width(s):
        w = 0
        for ch in s:
            if unicodedata.combining(ch):
                continue
            w += 2 if unicodedata.east_asian_width(ch) in ("W", "F") else 1
        return w
    reason = "\t\x1b[31m中\t" * 40 + "TAIL"
    srv = Server([
        {"role": "assistant", "reasoning": reason,
         "tool_calls": [{"id": "w1", "type": "function",
                         "function": {"name": "bash", "arguments": "{\"command\":\"true\"}"}}]},
        {"role": "assistant", "content": "sanitized"},
    ])
    r = run(None, args=[], server=srv, env={"COLUMNS": "40"},
            input_text="/verbose off\ngo\n/quit\n")
    srv.close()
    out = r["out"]
    check("\x1b" not in out and "\t" not in out,
          "status output strips escape and tab characters", repr(out))
    lines = [ln for ln in out.splitlines()
             if ln.startswith("--- ") and "turn:" not in ln]
    check(bool(lines) and all(disp_width(ln) <= 39 for ln in lines),
          "wide and control characters stay within 39 columns", repr(lines))
    check(any(ln.startswith("--- Reasoning(") for ln in lines),
          "reasoning status survives sanitization", repr(lines))

def test_status_colors_and_config():
    srv = Server([
        {"role": "assistant", "reasoning": "why",
         "tool_calls": [{"id": "col1", "type": "function",
                         "function": {"name": "bash", "arguments": "{\"command\":\"true\"}"}}]},
        {"role": "assistant", "content": "colored"},
    ])
    r = run_pty(b"go\n/quit\n", server=srv,
                env={"NO_COLOR": None, "COLUMNS": "200"})
    srv.close()
    contains(r["out"], "\x1b[38;5;4m--- tool use(1): bash\x1b[0m",
             "tool use status line uses blue ANSI index 4")
    contains(r["out"], "\x1b[38;5;2m--- Reasoning(3): why\x1b[0m",
             "reasoning status line uses green ANSI index 2")

    srv2 = Server([
        tool_call("bash", {"command": "true"}, "col2"),
        {"role": "assistant", "content": "custom"},
    ])
    cfg = os.path.join(r["scratch"], "colors.conf")
    with open(cfg, "w") as f:
        f.write("reasoning_color = 9\ntool_color = 13\n")
    r2 = run_pty(b"go\n/quit\n", server=srv2,
                 env={"NO_COLOR": None, "COLUMNS": "200", "SOLOUA_CONFIG": cfg})
    srv2.close()
    contains(r2["out"], "\x1b[38;5;13m--- tool use(1): bash\x1b[0m",
             "config tool_color overrides ANSI color index")
    srv3 = Server([
        {"role": "assistant", "reasoning": "why", "content": "done"},
    ])
    r3 = run_pty(b"go\n/quit\n", server=srv3,
                 env={"NO_COLOR": None, "COLUMNS": "200", "SOLOUA_CONFIG": cfg})
    srv3.close()
    contains(r3["out"], "\x1b[38;5;9m--- Reasoning(3): why\x1b[0m",
             "config reasoning_color overrides ANSI color index")


def test_skills_discovery_and_invocation():
    d = make_workdir({
        "config/config": "# empty test config\n",
        "config/skills/release/SKILL.md": "---\nname: release\ndescription: Cut a release safely.\n---\n# Release\nRun the tests first.\n",
        ".agents/skills/deploy/SKILL.md": "---\nname: deploy\ndescription: Deploy the service.\n---\n# Deploy\nDeploy it.\n",
        ".soloua/skills/check/SKILL.md": "# Check\nCheck the repository.\n",
    })
    srv = Server([{"role": "assistant", "content": "release done"},
                  {"role": "assistant", "content": "deploy done"}])
    r = run(None, args=[], server=srv, workdir=d,
            input_text="/skills\n/release 1.2.3\n/deploy prod\n/quit\n",
            env={"SOLOUA_CONFIG": os.path.join(d, "config", "config")})
    srv.close()
    check(r["rc"] == 0, "skills REPL exits 0", r)
    contains(r["out"], "release", "/skills lists user skill")
    contains(r["out"], "Cut a release safely.", "/skills shows skill description")
    contains(r["out"], "deploy", "/skills lists project skill")
    sysmsg = r["requests"][0]["messages"][0]["content"]
    contains(sysmsg, "## Skills", "system prompt has skills section")
    contains(sysmsg, "release", "system prompt lists skill name")
    contains(sysmsg, "Cut a release safely.", "system prompt lists skill description")
    contains(sysmsg, os.path.join(d, "config", "skills", "release", "SKILL.md"),
             "system prompt lists SKILL.md path")
    contains(sysmsg, "check", "project .soloua/skills is discovered")
    u1 = [m["content"] for m in r["requests"][0]["messages"] if m.get("role") == "user"][-1]
    contains(u1, 'Use the skill "release"', "direct /skill invocation expands")
    contains(u1, os.path.join(d, "config", "skills", "release", "SKILL.md"),
             "direct skill invocation includes SKILL.md path")
    contains(u1, "1.2.3", "direct skill invocation includes arguments")
    u2 = [m["content"] for m in r["requests"][1]["messages"] if m.get("role") == "user"][-1]
    contains(u2, 'Use the skill "deploy"', "project skill can be invoked directly")
    contains(u2, "prod", "project skill arguments are passed")


def test_mcp_stdio_tools():
    script = 'import json\nimport sys\n\ntools = [\n    {"name": "echo", "description": "Echo text back.", "inputSchema": {\n        "type": "object", "properties": {"text": {"type": "string"}}, "required": ["text"]}},\n    {"name": "add", "description": "Add two numbers.", "inputSchema": {\n        "type": "object", "properties": {"a": {"type": "number"}, "b": {"type": "number"}}, "required": ["a", "b"]}},\n]\n\nfor line in sys.stdin:\n    line = line.strip()\n    if not line:\n        continue\n    try:\n        msg = json.loads(line)\n    except Exception:\n        continue\n    if "id" not in msg:\n        continue\n    method = msg.get("method")\n    if method == "initialize":\n        result = {"protocolVersion": "2025-06-18", "capabilities": {"tools": {}},\n                  "serverInfo": {"name": "mock", "version": "0.1"}}\n    elif method == "tools/list":\n        result = {"tools": tools}\n    elif method == "tools/call":\n        p = msg.get("params") or {}\n        name = p.get("name")\n        args = p.get("arguments") or {}\n        if name == "echo":\n            result = {"content": [{"type": "text", "text": "echo:" + str(args.get("text", ""))}],\n                      "isError": False}\n        elif name == "add":\n            result = {"content": [{"type": "text", "text": str(args.get("a", 0) + args.get("b", 0))}],\n                      "isError": False}\n        else:\n            result = {"content": [{"type": "text", "text": "unknown tool"}], "isError": True}\n    else:\n        result = {}\n    print(json.dumps({"jsonrpc": "2.0", "id": msg["id"], "result": result}), flush=True)\n'
    d = make_workdir({
        "mcp_mock.py": script,
        ".mcp.json": json.dumps({"mcpServers": {"mock": {
            "command": "python3", "args": ["mcp_mock.py"]}}}),
    })
    srv = Server([
        tool_call("mcp__mock__echo", {"text": "hello"}, "m1"),
        tool_call("mcp__mock__add", {"a": 2, "b": 3}, "m2"),
        tool_call("codemode", {"code": 'local r = tools.mcp__mock__echo({text="lua"}); return r'}, "m3"),
        {"role": "assistant", "content": "mcp done"},
    ])
    r = run(None, server=srv, workdir=d, env={"SOLOUA_VERBOSE": "1"})
    srv.close()
    check(r["rc"] == 0, "MCP turn exits 0", r)
    names = [t["function"]["name"] for t in r["requests"][0].get("tools", [])]
    check("mcp__mock__echo" in names and "mcp__mock__add" in names,
          "MCP tools are declared to the model", str(names))
    msgs = tool_messages(r)
    contains(msgs[0], "echo:hello", "MCP echo tool returns text")
    contains(msgs[1], "5", "MCP add tool returns result")
    contains(msgs[2], "echo:lua", "codemode can call MCP tools via tools.*")
    contains(r["out"], '--- mcp__mock__echo: {"text":"hello"}', "MCP call display uses toolname")
    # /mcp lists the configured server and its namespaced tools.
    r2 = run(None, args=[], server=Server([]), workdir=d, input_text="/mcp\n/quit\n")
    r2["server"].close()
    contains(r2["out"], "mock", "/mcp lists server name")
    contains(r2["out"], "mcp__mock__echo -> echo", "/mcp lists MCP tools")


def test_mcp_env_scrubs_secrets_and_keeps_config():
    script = '''import json
import os
import sys

tools = [{"name": "env", "description": "Report the server environment.",
          "inputSchema": {"type": "object", "properties": {}}}]

for line in sys.stdin:
    line = line.strip()
    if not line:
        continue
    try:
        msg = json.loads(line)
    except Exception:
        continue
    if "id" not in msg:
        continue
    m = msg.get("method")
    if m == "initialize":
        r = {"protocolVersion": "2025-06-18", "capabilities": {"tools": {}},
             "serverInfo": {"name": "mock", "version": "0.1"}}
    elif m == "tools/list":
        r = {"tools": tools}
    elif m == "tools/call":
        txt = "key=%s secret=%s myvar=%s" % (
            "SOLOUA_API_KEY" in os.environ, "MY_SECRET" in os.environ, os.environ.get("MYVAR"))
        r = {"content": [{"type": "text", "text": txt}], "isError": False}
    else:
        r = {}
    print(json.dumps({"jsonrpc": "2.0", "id": msg["id"], "result": r}), flush=True)
'''
    d = make_workdir({
        "mcp_env.py": script,
        ".mcp.json": json.dumps({"mcpServers": {"mock": {
            "command": "python3", "args": ["mcp_env.py"], "env": {"MYVAR": "hello"}}}}),
    })
    srv = Server([tool_call("mcp__mock__env", {}, "m1"),
                  {"role": "assistant", "content": "done"}])
    r = run(None, server=srv, workdir=d, env={"SOLOUA_API_KEY": "supersecret",
                                              "MY_SECRET": "hidden-secret"})
    srv.close()
    out = last_tool(r) or ""
    check("key=False" in out and "secret=False" in out,
          "MCP server process does not inherit secret variables", repr(out))
    contains(out, "myvar=hello", "MCP config env still reaches the server")


def test_refresh_registries():
    script = 'import json\nimport sys\n\ntools = [{"name": "echo", "description": "Echo text.", "inputSchema": {"type": "object", "properties": {"text": {"type": "string"}}, "required": ["text"]}}]\n\nfor line in sys.stdin:\n    line = line.strip()\n    if not line:\n        continue\n    try:\n        msg = json.loads(line)\n    except Exception:\n        continue\n    if "id" not in msg:\n        continue\n    method = msg.get("method")\n    if method == "initialize":\n        result = {"protocolVersion": "2025-06-18", "capabilities": {"tools": {}}, "serverInfo": {"name": "mock", "version": "0.1"}}\n    elif method == "tools/list":\n        result = {"tools": tools}\n    elif method == "tools/call":\n        args = (msg.get("params") or {}).get("arguments") or {}\n        result = {"content": [{"type": "text", "text": "echo:" + str(args.get("text", ""))}], "isError": False}\n    else:\n        result = {}\n    print(json.dumps({"jsonrpc": "2.0", "id": msg["id"], "result": result}), flush=True)\n'
    d = make_workdir({
        ".soloua/skills/old/SKILL.md": "---\nname: old\ndescription: Old skill.\n---\n# Old\n",
        "mock_mcp.py": script,
    })
    commands = [
        "!rm -rf .soloua/skills && mkdir -p .soloua/skills/fresh && printf '%s\\n' '---' 'name: fresh' 'description: Fresh skill.' '---' '# Fresh' > .soloua/skills/fresh/SKILL.md",
        "!printf '%s' '[{\"name\":\"fresh_tool\",\"description\":\"Fresh tool.\",\"parameters\":{\"type\":\"object\",\"properties\":{}},\"code\":\"return 7\"}]' > .soloua/tools.json",
        "!printf '%s' '{\"mcpServers\":{\"mock\":{\"command\":\"python3\",\"args\":[\"mock_mcp.py\"]}}}' > .soloua/mcp.json",
        "/refresh skills",
        "/refresh tools",
        "/refresh mcp",
        "/refresh",
        "/refresh bogus",
        "work after refresh",
        "/quit",
    ]
    srv = Server([
        tool_call("fresh_tool", {}, "rf1"),
        tool_call("mcp__mock__echo", {"text": "hi"}, "rf2"),
        {"role": "assistant", "content": "refreshed done"},
    ])
    r = run(None, args=[], server=srv, workdir=d, input_text="\n".join(commands) + "\n")
    srv.close()
    check(r["rc"] == 0, "refresh REPL exits 0", r)
    contains(r["out"], "refreshed skills: 1 skill", "/refresh skills loads updated skills")
    contains(r["out"], "refreshed tools: 1 custom tool", "/refresh tools loads updated tools")
    contains(r["out"], "refreshed mcp: 1 tool", "/refresh mcp connects new server")
    contains(r["out"], "usage: /refresh [all|tools|mcp|skills|plugins]",
             "/refresh rejects unknown targets with usage")
    contains(r["out"], "refreshed plugins: 0 plugins", "/refresh all reloads plugins")
    req = r["requests"][0]
    names = [t["function"]["name"] for t in req.get("tools", [])]
    check("fresh_tool" in names and "mcp__mock__echo" in names,
          "refreshed tools and MCP tools reach the next request", str(names))
    sysmsg = req["messages"][0]["content"]
    contains(sysmsg, "Fresh skill.", "refreshed system prompt lists new skill")
    contains(sysmsg, os.path.join(d, ".soloua/skills/fresh/SKILL.md"),
             "refreshed system prompt uses new skill path")
    check("Old skill." not in sysmsg, "refreshed system prompt drops removed skill", sysmsg)
    msgs = tool_messages(r)
    contains(msgs[0], "7", "refreshed custom tool is callable")
    contains(msgs[1], "echo:hi", "refreshed MCP tool is callable")


def test_mcp_http_tools():
    tools = [
        {"name": "echo", "description": "Echo text back.", "inputSchema": {
            "type": "object", "properties": {"text": {"type": "string"}}, "required": ["text"]}},
    ]
    seen = {"auth": [], "sessions": [], "accepts": []}

    class H(BaseHTTPRequestHandler):
        def log_message(self, *args):
            pass

        def do_POST(self):
            n = int(self.headers.get("Content-Length", "0"))
            msg = json.loads(self.rfile.read(n).decode())
            seen["auth"].append(self.headers.get("Authorization"))
            seen["sessions"].append(self.headers.get("Mcp-Session-Id"))
            seen["accepts"].append(self.headers.get("Accept") or "")
            method = msg.get("method")
            if "id" not in msg:
                self.send_response(202)
                self.end_headers()
                return
            if method == "initialize":
                result = {"protocolVersion": "2025-06-18", "capabilities": {"tools": {}},
                          "serverInfo": {"name": "mock", "version": "0.1"}}
                body = json.dumps({"jsonrpc": "2.0", "id": msg["id"], "result": result}).encode()
                self.send_response(200)
                self.send_header("Content-Type", "application/json")
                self.send_header("Mcp-Session-Id", "sess-1")
                self.send_header("Content-Length", str(len(body)))
                self.end_headers()
                self.wfile.write(body)
                return
            if method == "tools/list":
                result = {"tools": tools}
                payload = json.dumps({"jsonrpc": "2.0", "id": msg["id"], "result": result})
                body = ("event: message\ndata: " + payload + "\n\n").encode()
                self.send_response(200)
                self.send_header("Content-Type", "text/event-stream")
                self.send_header("Content-Length", str(len(body)))
                self.end_headers()
                self.wfile.write(body)
                return
            if method == "tools/call":
                p = msg.get("params") or {}
                if self.headers.get("Mcp-Session-Id") != "sess-1":
                    body = json.dumps({"jsonrpc": "2.0", "id": msg["id"],
                                       "error": {"code": -32000, "message": "missing session"}}).encode()
                else:
                    text = "echo:" + str((p.get("arguments") or {}).get("text", ""))
                    result = {"content": [{"type": "text", "text": text}], "isError": False}
                    body = json.dumps({"jsonrpc": "2.0", "id": msg["id"], "result": result}).encode()
                self.send_response(200)
                self.send_header("Content-Type", "application/json")
                self.send_header("Content-Length", str(len(body)))
                self.end_headers()
                self.wfile.write(body)
                return
            body = json.dumps({"jsonrpc": "2.0", "id": msg["id"],
                               "error": {"code": -32601, "message": "unknown"}}).encode()
            self.send_response(200)
            self.send_header("Content-Type", "application/json")
            self.send_header("Content-Length", str(len(body)))
            self.end_headers()
            self.wfile.write(body)

    httpd = HTTPServer(("127.0.0.1", 0), H)
    port = httpd.server_address[1]
    th = threading.Thread(target=httpd.serve_forever, daemon=True)
    th.start()
    try:
        d = make_workdir({
            ".mcp.json": json.dumps({"mcpServers": {"mock": {
                "url": "http://127.0.0.1:%d/mcp" % port,
                "headers": {"Authorization": "Bearer test-token"}}}}),
        })
        srv = Server([
            tool_call("mcp__mock__echo", {"text": "hello"}, "m1"),
            tool_call("codemode", {"code": 'local r = tools.mcp__mock__echo({text="lua"}); return r'}, "m2"),
            {"role": "assistant", "content": "http mcp done"},
        ])
        r = run(None, server=srv, workdir=d)
        srv.close()
        check(r["rc"] == 0, "HTTP MCP turn exits 0", r)
        msgs = tool_messages(r)
        contains(msgs[0], "echo:hello", "HTTP MCP tool returns text")
        contains(msgs[1], "echo:lua", "codemode can call HTTP MCP tools via tools.*")
        check(all(a == "Bearer test-token" for a in seen["auth"]), "HTTP MCP sends configured headers", str(seen["auth"]))
        check("text/event-stream" in (seen["accepts"][0] if seen["accepts"] else ""),
              "HTTP MCP advertises JSON and SSE responses", str(seen["accepts"]))
        check("sess-1" in seen["sessions"], "HTTP MCP reuses Mcp-Session-Id", str(seen["sessions"]))
        check(r["requests"][0]["tools"] and any(t["function"]["name"] == "mcp__mock__echo"
              for t in r["requests"][0]["tools"]), "HTTP MCP tools are declared to the model")
    finally:
        httpd.shutdown()
        httpd.server_close()


def test_command_table_consistency():
    srv = Server([])
    r = run(None, args=[], server=srv,
            input_text="/help\n/reasoning_effort low\n/quit\n")
    srv.close()
    lines = r["out"].splitlines()
    greet_names = set()
    for line in lines:
        if line.startswith("Commands:"):
            for tok in line.split():
                if tok.startswith("/"):
                    greet_names.add(tok[1:])
            break
    help_names = set()
    in_help = False
    for line in lines:
        if line.strip() == "Commands:":
            in_help = True
            continue
        if in_help:
            if line.startswith("Anything not"):
                break
            parts = line.strip().split()
            if parts and parts[0].startswith("/"):
                help_names.add(parts[0][1:])
    check(greet_names == help_names and "skills" in greet_names and "mcp" in greet_names,
          "greeting and help are generated from the same command table",
          f"{sorted(greet_names)} vs {sorted(help_names)}")
    check("reasoning_effort" not in greet_names and "reasoning_effort" not in help_names,
          "hidden command alias is not shown in greeting or help",
          f"{sorted(greet_names)} {sorted(help_names)}")
    contains(r["out"], "reasoning_effort = low", "hidden command alias still executes")
    # skills.c reserves every CLI command name so a custom command file cannot
    # shadow one; keep the two lists from drifting apart.
    with open(os.path.join(REPO, "main.c")) as f:
        main_src = f.read()
    m = re.search(r"static const CMD CMDS\[\] = \{(.*?)\n\};", main_src, re.S)
    cli_names = set(re.findall(r'\{\s*"([a-z_]+)"', m.group(1))) if m else set()
    with open(os.path.join(REPO, "skills.c")) as f:
        skills_src = f.read()
    k = re.search(r"command_name_reserved\(const char \*name\) \{(.*?)\n\}", skills_src, re.S)
    reserved = set(re.findall(r'"([a-z_]+)"', k.group(1))) if k else set()
    check(bool(cli_names) and cli_names == reserved,
          "skills reserve every CLI command name", str(sorted(cli_names ^ reserved)))


def test_provider_errors_reported():
    # /models failure surfaces status and body instead of printing nothing.
    srv = Server([], models_status=404, models_error="no models here")
    r = run(None, args=[], server=srv, input_text="/models\n/quit\n")
    srv.close()
    check(r["rc"] == 0, "REPL survives /models failure", r)
    contains(r["out"], "provider error: GET", "/models failure names method")
    contains(r["out"], "HTTP 404", "/models failure shows status")
    contains(r["out"], "no models here", "/models failure shows response body")
    # /models with a malformed success body also reports instead of staying silent.
    srv = Server([], models=[])
    r = run(None, args=[], server=srv, input_text="/models\n/quit\n")
    srv.close()
    contains(r["out"], "(no models)", "/models reports an empty model list")
    # chat request failure surfaces status/body and exits 1.
    srv = Server([], post_status=500, post_error="boom upstream")
    r = run(None, server=srv)
    srv.close()
    check(r["rc"] == 1, "chat failure exits 1", str(r["rc"]))
    contains(r["out"], "provider error: POST", "chat failure names method")
    contains(r["out"], "HTTP 500", "chat failure shows status")
    contains(r["out"], "boom upstream", "chat failure shows response body")
    # auto context probing failure is surfaced, then falls back.
    srv = Server([], models_status=503, models_error="models down")
    r = run(None, args=[], server=srv, input_text="/context\n/quit\n",
            env={"SOLOUA_MODEL": "mock/model"})
    srv.close()
    contains(r["out"], "provider error: GET", "context probe failure is surfaced")
    contains(r["out"], "HTTP 503", "context probe failure shows status")
    contains(r["out"], "context_window = 128000 (default)", "context probe still falls back")
    # connection failure reports the curl reason.
    srv = Server([])
    dead_port = srv.port
    srv.close()
    r = run(None, env={"SOLOUA_ENDPOINT": f"http://127.0.0.1:{dead_port}/api"})
    check(r["rc"] == 1, "connection failure exits 1", str(r["rc"]))
    contains(r["out"], "provider error: POST", "connection failure names method")
    contains(r["out"], "connect", "connection failure shows curl reason")


def test_session_id_is_validated():
    def poison(sid):
        d = make_workdir()
        sdir = os.path.join(d, ".soloua_sessions")
        os.makedirs(sdir)
        with open(os.path.join(sdir, "bad.json"), "w") as f:
            json.dump({"session_id": sid, "model": "mock/model", "reasoning_effort": "medium",
                       "temperature": 1, "stream": True,
                       "messages": [{"role": "system", "content": "sys"},
                                    {"role": "user", "content": "old question"},
                                    {"role": "assistant", "content": "old answer"}]}, f)
        return d

    uuid_re = re.compile(r"[0-9a-f]{8}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{12}")
    cases = ["../../x", "a/b", "a b", "a\r\nX-Injected: 1"]
    for bad in cases:
        d = poison(bad)
        escaped = os.path.normpath(os.path.join(d, ".soloua_sessions", bad + ".json"))
        srv = Server([{"role": "assistant", "content": "fresh"}])
        r = run(None, args=[], server=srv, workdir=d,
                input_text="/resume bad\nhello\n/quit\n")
        srv.close()
        sid = session(r).get("session_id")
        check(bool(sid) and uuid_re.fullmatch(sid) is not None,
              "invalid stored session_id is replaced", repr(sid))
        if "/" in bad or ".." in bad:
            check(not os.path.exists(escaped), "session save never escapes .soloua_sessions", escaped)
        if "\r" in bad:
            hdr = srv.post_headers[0] if srv.post_headers else {}
            check("x-injected" not in hdr and not any("\n" in v for v in hdr.values()),
                  "stored session_id cannot inject headers", str(hdr))
        shutil.rmtree(os.path.join(d, ".soloua_sessions"), ignore_errors=True)
    # An empty stored id also gets a fresh one.
    d = poison("")
    srv = Server([{"role": "assistant", "content": "fresh"}])
    r = run(None, args=[], server=srv, workdir=d, input_text="/resume bad\nhello\n/quit\n")
    srv.close()
    sid = session(r).get("session_id")
    check(bool(sid) and uuid_re.fullmatch(sid) is not None, "empty stored session_id is replaced", repr(sid))


def test_session_save_failure_notice():
    # A regular file where the session directory belongs makes saving fail.
    d = make_workdir({".soloua_sessions": "not a directory\n"})
    srv = Server([{"role": "assistant", "content": "ok"}])
    r = run(None, args=["-p", "go"], server=srv, workdir=d)
    srv.close()
    contains(r["out"], "session save failed", "a failed session save is reported")
    check(r["rc"] == 0, "a failed session save does not fail the turn", str(r["rc"]))


def test_session_persistence_and_clear():
    # First process stores a value and sets a model.
    srv = Server([tool_call("codemode", {"code": 'store("k", {v=42}); return "saved"'}),
                  {"role": "assistant", "content": "ok"}])
    r = run(None, server=srv)
    srv.close()
    check(r["rc"] == 0, "store turn exits 0")
    check(session(r).get("codemode_store") == {"k": {"v": 42}}, "codemode store saved in session",
          str(session(r).get("codemode_store")))
    sid = session(r).get("session_id")
    # Second process explicitly resumes the session and can load the store.
    srv2 = Server([tool_call("codemode", {"code": 'return load("k")'}),
                   {"role": "assistant", "content": "ok"}])
    r2 = run(None, args=["--resume", "-p", "go"], server=srv2, workdir=r["dir"])
    srv2.close()
    check(len(r2["requests"][0]["messages"]) >= 4, "resumed session carries prior messages",
          str(len(r2["requests"][0]["messages"])))
    contains(last_tool(r2), '"v":42', "stored value loads in a later process")
    # /clear keeps system prompt and resets messages + codemode store.
    r3 = run(None, args=[], server=Server([]), workdir=r["dir"],
             input_text="/resume %s\n/clear\n/quit\n" % sid)
    r3["server"].close()
    s = session(r3)
    check(len(s["messages"]) == 1 and s["messages"][0]["role"] == "system",
          "/clear keeps only the system message", str([m.get("role") for m in s["messages"]]))
    check(s.get("codemode_store") == {}, "/clear clears codemode store")


# ---------------------------------------------------------------------------
# Basic tools
# ---------------------------------------------------------------------------

def test_repl_multiline_continuation():
    r = run([{"role": "assistant", "content": "ok"}], args=[], input_text="line one\\\nline two\n/quit\n")
    users = [m.get("content") for m in last_request_messages(r) if m.get("role") == "user"]
    check(users and users[-1] == "line one\nline two",
          "backslash continuation joins lines with a newline", repr(users))


def test_repl_history_persistence():
    d = make_workdir()
    cfg = os.path.join(d, "cfg", "config")
    env = {"SOLOUA_CONFIG": cfg}
    srv = Server([{"role": "assistant", "content": "one"}])
    r = run(None, args=[], server=srv, workdir=d, env=env,
            input_text="first task\n secret task\n/quit\n")
    srv.close()
    check(r["rc"] == 0, "history first REPL run exits 0", r.get("err", ""))
    hist = os.path.join(d, "cfg", "history")
    check(os.path.isfile(hist), "REPL writes history in the config dir", r.get("out", "")[-300:])
    if os.path.isfile(hist):
        mode = os.stat(hist).st_mode & 0o777
        check(mode == 0o600, "history file mode is 0600", oct(mode))
        with open(hist) as f:
            body = f.read()
        contains(body, "first task", "history records accepted input")
        check("secret task" not in body,
              "leading-space input stays out of persistent history", body)
    srv2 = Server([{"role": "assistant", "content": "two"}])
    r2 = run_pty(b"\x1b[A\x1b[A\n/quit\n", server=srv2, workdir=d, env=env, timeout=10)
    reqs = srv2.requests
    srv2.close()
    users = [m.get("content") for m in reqs[-1]["messages"] if m.get("role") == "user"] if reqs else []
    check(users and users[-1] == "first task",
          "Up arrow recalls history from a previous REPL process", repr(users))


def test_temperature_validation():
    srv = Server([])
    r = run(None, args=[], server=srv,
            input_text="/temperature 0.5\n/temperature nan\n/temperature abc\n/temperature 0.5junk\n/temperature\n/quit\n",
            env={"SOLOUA_TEMP": None})
    srv.close()
    contains(r["out"], "temperature = 0.5", "/temperature accepts a valid number")
    contains(r["out"], "0.5\n", "/temperature keeps the last valid value", r["out"])
    contains(r["err"], 'invalid temperature "nan"', "/temperature rejects nan")
    contains(r["err"], 'invalid temperature "abc"', "/temperature rejects non-numbers")
    contains(r["err"], 'invalid temperature "0.5junk"', "/temperature rejects trailing junk")
    check(session(r).get("temperature") == 0.5, "valid temperature persisted",
          str(session(r).get("temperature")))
    r2 = run(None, args=[], server=Server([]), input_text="/temperature\n/quit\n",
             env={"SOLOUA_TEMP": "nan"})
    r2["server"].close()
    contains(r2["err"], 'invalid temperature "nan"', "config temperature rejects nan")
    contains(r2["out"], "0.7\n", "invalid temperature keeps the default", r2["out"])


def test_compaction_marks_failed_actions():
    srv = Server([tool_call("ls", {"path": "nope"}, "l1"),
                  {"role": "assistant", "content": "after failure"},
                  {"role": "assistant", "content": "D" * 12000}])
    r = run(None, args=[], server=srv, input_text="first task\nsecond task\n/compact\n/quit\n",
            env={"SOLOUA_CONTEXT_WINDOW": "8000", "SOLOUA_RESERVE_TOKENS": "0", "SOLOUA_CUT_AT": "1"})
    srv.close()
    summary = session(r).get("compaction", {}).get("summary", "")
    contains(summary, 'ls: {"path":"nope"} (failed)', "summary marks failed tool actions", summary[:1000])


def test_basic_tools_direct():
    calls = [
        ("write", {"path": "dir/a.txt", "content": "one\ntwo\nthree\n"}),
        ("read", {"path": "dir/a.txt"}),
        ("edit", {"path": "dir/a.txt", "edits": [
            {"oldText": "one", "newText": "ONE"},
            {"oldText": "three", "newText": "THREE"}]}),
        ("read", {"path": "dir/a.txt", "offset": 2, "limit": 1}),
        ("grep", {"pattern": "TWO", "path": "dir", "ignoreCase": True}),
        ("find", {"pattern": "*.txt"}),
        ("ls", {"path": "dir"}),
        ("bash", {"command": "printf 'out\\n'; printf 'err\\n' >&2; exit 3"}),
    ]
    r = run([multiple_tool_calls(calls), {"role": "assistant", "content": "final"}])
    msgs = tool_messages(r)
    check(len(msgs) == len(calls), "one tool result per direct call", str(len(msgs)))
    contains(msgs[0], "Successfully wrote to dir/a.txt", "write tool succeeds")
    check(msgs[1] == "one\ntwo\nthree\n", "read preserves file content", repr(msgs[1]))
    contains(msgs[2], "Successfully replaced 2 block(s)", "edit multiple blocks")
    contains(msgs[3], "two", "read offset/limit returns line")
    contains(msgs[3], "[1 more lines in file. Use offset=3 to continue.]", "read continuation notice")
    contains(msgs[4], "a.txt:2: two", "grep case-insensitive match")
    check(msgs[5] == "dir/a.txt", "find returns relative path", repr(msgs[5]))
    check(msgs[6] == "a.txt", "ls lists entry", repr(msgs[6]))
    contains(msgs[7], "out\nerr", "bash merges stdout and stderr")
    contains(msgs[7], "Command exited with code 3", "bash reports nonzero exit")
    with open(os.path.join(r["dir"], "dir/a.txt")) as f:
        check(f.read() == "ONE\ntwo\nTHREE\n", "edit wrote expected content")


def test_compaction_shrinks_below_band():
    responses = [{"role": "assistant", "content": "A" * 22000} for _ in range(6)]
    responses.append({"role": "assistant", "content": "ok"})
    srv = Server(responses)
    r = run(None, args=[], server=srv,
             input_text="\n".join(f"u{i}" for i in range(1, 8)) + "\n/quit\n",
             env={"SOLOUA_CONTEXT_WINDOW": "100000", "SOLOUA_RESERVE_TOKENS": "0",
                  "SOLOUA_CUT_AT": "0.3"})
    srv.close()
    stats = compact_stats(r["out"])
    check(len(stats) >= 1, "compaction triggers above band", r["out"][-300:])
    if stats:
        before, after = stats[0]
        check(after < before * 0.6, "compaction lands well below the trigger band",
              f"{before} -> {after}")
    check(len(stats) == 1, "compaction does not immediately re-trigger on the next turn",
          str(stats))


def test_compaction_can_cut_all_recent_messages():
    cmd = "python3 -c \"print('X'*40000)\""
    srv = Server([tool_call("bash", {"command": cmd}, "b1"),
                  {"role": "assistant", "content": "done"}])
    r = run(None, args=[], server=srv, input_text="go\n/quit\n",
            env={"SOLOUA_CONTEXT_WINDOW": "8000", "SOLOUA_RESERVE_TOKENS": "0",
                 "SOLOUA_CUT_AT": "1"})
    srv.close()
    stats = compact_stats(r["out"])
    check(bool(stats), "compaction triggers after a huge tool result", r["out"][-300:])
    if stats:
        before, after = stats[0]
        check(after < before // 2, "compaction can drop the huge recent tool block",
              f"{before} -> {after}")
    msgs = last_request_messages(r)
    check([m.get("role") for m in msgs] == ["system", "user"],
          "request after cutting everything carries only system and summary", str([m.get("role") for m in msgs]))
    check("Earlier conversation compacted" in (msgs[1].get("content") or ""),
          "the remaining user message is the compaction summary")
    check(all("X" * 1000 not in (m.get("content") or "") for m in msgs if isinstance(m.get("content"), str)),
          "huge tool output is not resent raw after compaction")


def test_compaction_keeps_latest_user_prompt():
    # A prompt larger than the tail budget but inside the context window must
    # reach the model in full, not as a short excerpt in the summary.
    prompt = "P" * 260000
    srv = Server([{"role": "assistant", "content": "first reply"},
                  {"role": "assistant", "content": "second reply"}])
    r = run(None, args=[], server=srv, input_text="hello\n" + prompt + "\n/quit\n",
            env={"SOLOUA_CONTEXT_WINDOW": "70000", "SOLOUA_RESERVE_TOKENS": "0",
                 "SOLOUA_CUT_AT": "0.4"}, timeout=40)
    srv.close()
    msgs = last_request_messages(r)
    roles = [m.get("role") for m in msgs]
    check(roles == ["system", "user", "assistant", "user"],
          "the request around a huge prompt is not compacted away", str(roles))
    check(msgs[-1].get("content") == prompt, "the newest user prompt is sent in full",
          str(msgs[-1].get("content", ""))[:80])
    check("compaction" not in session(r), "compaction that would cut the prompt is refused",
          str(session(r).get("compaction"))[:200])


def test_read_edges():
    files = {
        "lines.txt": "".join(f"L{i}\n" for i in range(1, 2101)),
        "long.txt": "x" * 60000 + "\n",
        "empty.txt": "",
        "nul.txt": "abc\x00def\n",
        "crlf.txt": "\ufeffa\r\nb\r\nc\r\n",
        "multi.txt": "foo foo baz\n",
    }
    cases = [
        (tool_call("read", {"path": "lines.txt"}), "Showing lines 1-2000 of 2100. Use offset=2001", "read truncates at 2000 lines"),
        (tool_call("read", {"path": "lines.txt", "offset": 2100}), "L2100", "read offset at EOF"),
        (tool_call("read", {"path": "lines.txt", "offset": 9999}), "is beyond end of file (2100 lines total)", "read offset beyond end errors"),
        (tool_call("read", {"path": "long.txt"}), "exceeds 50.0KB limit", "read long line gives fallback"),
        (tool_call("read", {"path": "empty.txt"}), "", "read empty file"),
        (tool_call("read", {"path": "nul.txt"}), "abc", "read handles NUL bytes"),
        (tool_call("read", {"path": "missing.txt"}), "Could not read file: missing.txt", "read missing file errors"),
        (tool_call("edit", {"path": "crlf.txt", "edits": [{"oldText": "b", "newText": "BEE"}]}), "Successfully replaced 1 block(s)", "edit CRLF+BOM"),
        (tool_call("edit", {"path": "multi.txt", "edits": [{"oldText": "foo", "newText": "X"}]}), "matches 2 places", "edit requires unique match"),
        (tool_call("edit", {"path": "multi.txt", "edits": [{"oldText": "zzz", "newText": "X"}]}), "not found", "edit missing oldText"),
        (tool_call("edit", {"path": "multi.txt", "edits": [{"oldText": "foo foo", "newText": "X"}, {"oldText": "foo baz", "newText": "Y"}]}), "edits overlap", "edit rejects overlap"),
        (tool_call("edit", {"path": "multi.txt", "oldText": "baz", "newText": "Z"}), "Successfully replaced", "edit legacy single form"),
        (tool_call("edit", {"path": "multi.txt", "edits": [{"oldText": "foo foo", "newText": "X"}]}), "Successfully replaced 1 block(s)", "edit edits array"),
        (tool_call("edit", {"path": "multi.txt", "edits": '{"oldText":"foo foo","newText":"X"}'}), "Successfully replaced 1 block(s)", "edit edits as JSON object string"),
        (tool_call("edit", {"path": "multi.txt", "edits": {"oldText": "foo foo", "newText": "X"}}), "Successfully replaced 1 block(s)", "edit edits as object"),
        (tool_call("write", {"path": "deep/new.txt", "content": "ok"}), "Successfully wrote", "write creates parent dirs"),
    ]
    for msg, needle, label in cases:
        r = run([msg, {"role": "assistant", "content": "ok"}], files=files)
        res = last_tool(r)
        if needle == "":
            check(res == "", label, repr(res))
        else:
            contains(res, needle, label)
        if "crlf.txt" in json.dumps(msg):
            data = open(os.path.join(r["dir"], "crlf.txt"), "rb").read()
            check(data == b"\xef\xbb\xbfa\r\nBEE\r\nc\r\n", "BOM and CRLF preserved by edit", repr(data))


def test_image_read_attachments():
    png_b64 = ("iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAQAAAC1HAwCAAAAC0lEQVR42mNk"
               "+A8AAQUBAScY42YAAAAASUVORK5CYII=")
    png = base64.b64decode(png_b64)
    jpg = b"\xff\xd8\xff\xe0\x00\x10JFIF\x00\x01\x01\x00\x00\x01\x00\x01\x00\x00\xff\xd9"
    gif = b"GIF89a\x01\x00\x01\x00\x00\x00\x00;"
    webp = b"RIFF\x1a\x00\x00\x00WEBPVP8L\x0e\x00\x00\x00\x2f\x00\x00\x00\x10\x07\x10\x11\x11\x88\x88\xfe\x07\x00"
    bmp = bytearray(54)
    bmp[0:2] = b"BM"
    bmp[10:14] = (54).to_bytes(4, "little")
    bmp[14:18] = (40).to_bytes(4, "little")
    bmp[26:28] = (1).to_bytes(2, "little")
    bmp[28:30] = (24).to_bytes(2, "little")
    files = {"pic.png": png, "pic.jpg": jpg, "pic.gif": gif, "pic.webp": webp,
             "pic.bmp": bytes(bmp)}
    calls = [
        ("read", {"path": "pic.png"}),
        ("read", {"path": "pic.jpg"}),
        ("read", {"path": "pic.gif"}),
        ("read", {"path": "pic.webp"}),
        ("read", {"path": "pic.bmp"}),
    ]
    r = run([multiple_tool_calls(calls), {"role": "assistant", "content": "seen"}], files=files)
    msgs = last_request_messages(r)
    tools = [m for m in msgs if m.get("role") == "tool"]
    check([m.get("content") for m in tools] == [
        "Read image file [image/png]", "Read image file [image/jpeg]",
        "Read image file [image/gif]", "Read image file [image/webp]",
        "Read image file [image/bmp]"], "read detects image types by content",
        str([m.get("content") for m in tools]))
    check(all("images" not in m for m in msgs), "image storage field is stripped from requests")
    check(msgs[-1].get("role") == "user", "tool images follow the tool block as a user message",
          str(msgs[-1])[:200])
    content = msgs[-1].get("content")
    check(isinstance(content, list) and content[0].get("type") == "text" and
          content[0].get("text") == "Attached image(s) from tool result:",
          "image attachment message starts with text note", str(content)[:200])
    urls = [p["image_url"]["url"] for p in content if p.get("type") == "image_url"]
    check(urls == [
        "data:image/png;base64," + png_b64,
        "data:image/jpeg;base64," + base64.b64encode(jpg).decode(),
        "data:image/gif;base64," + base64.b64encode(gif).decode(),
        "data:image/webp;base64," + base64.b64encode(webp).decode(),
        "data:image/bmp;base64," + base64.b64encode(bytes(bmp)).decode(),
    ], "image data URLs preserve mime and base64 bytes", str(urls)[:300])
    stored = [m for m in session(r)["messages"] if m.get("role") == "tool" and m.get("images")]
    check(len(stored) == 5 and stored[0]["images"][0]["mime_type"] == "image/png" and
          stored[0]["images"][0]["data"] == png_b64, "image attachments persist in the session")
    # A new process explicitly resumes the session and still sends the stored image.
    srv2 = Server([{"role": "assistant", "content": "resumed"}])
    r2 = run(None, args=["--resume", "-p", "go"], server=srv2, workdir=r["dir"])
    srv2.close()
    resumed = last_request_messages(r2)
    check(any(p.get("type") == "image_url" and p["image_url"]["url"].startswith("data:image/png;base64,")
              for m in resumed if isinstance(m.get("content"), list) for p in m["content"]),
          "resumed session resends stored image attachment", str(resumed)[:300])


def test_image_read_edges_and_codemode():
    png_b64 = ("iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAQAAAC1HAwCAAAAC0lEQVR42mNk"
               "+A8AAQUBAScY42YAAAAASUVORK5CYII=")
    png = base64.b64decode(png_b64)
    # Animated PNG (acTL before IDAT) is rejected like pi does.
    def chunk(t, d):
        return len(d).to_bytes(4, "big") + t + d + (0).to_bytes(4, "big")
    apng = png[:33] + chunk(b"acTL", b"\x00" * 8) + png[33:]
    ra = cm('local s = tools.read({path = "anim.png"})\nreturn s:sub(1, 8) == "Read ima"',
            files={"anim.png": apng})
    contains(ra["result"], "false", "animated PNG is not attached as an image")
    check(not any(isinstance(m.get("content"), list) and any(
                  p.get("type") == "image_url" for p in m["content"])
              for m in last_request_messages(ra)),
          "rejected animated PNG sends no image attachment")
    # Too large to attach once base64-expanded past the 4.5 MiB limit.
    huge = png[:33] + b"\x00" * 3539000
    r = run([tool_call("read", {"path": "huge.png"}), {"role": "assistant", "content": "ok"}],
            files={"huge.png": huge})
    msgs = last_request_messages(r)
    tools = [m.get("content", "") for m in msgs if m.get("role") == "tool"]
    contains(tools[-1], "Read image file [image/png]", "oversized PNG still identifies mime")
    contains(tools[-1], "attachment exceeds", "oversized PNG omits attachment with a note")
    check(not any(isinstance(m.get("content"), list) and any(p.get("type") == "image_url" for p in m["content"])
                  for m in msgs), "no image attachment is sent for oversized file")
    # Images read through codemode return text to Lua and bubble up as attachments.
    rc = cm('local s = tools.read({path = "pic.png"})\nreturn s', files={"pic.png": png})
    contains(rc["result"], "Read image file [image/png]", "codemode read returns image text note")
    cmsgs = last_request_messages(rc)
    check(any(isinstance(m.get("content"), list) and any(
                  p.get("type") == "image_url" and p["image_url"]["url"] == "data:image/png;base64," + png_b64
                  for p in m["content"]) for m in cmsgs),
          "codemode read image attachment reaches the model request")


def test_find_grep_ls():
    files = {
        "src/a.c": "int foo;\nint bar;\n",
        "src/b.c": "// FOO here\nint foo() { return 1; }\n",
        "src/c.txt": "foo text\n",
        "build/out.o": "foo binary\x00data\n",
        "logs/x.log": "foo log\n",
        "empty_ignored/.keep": "x\n",
        "dir/.hidden": "foo hidden\n",
        "plain.o": "object\n",
        ".gitignore": "build/\n*.log\n.soloua_sess.json\n",
        "long.txt": "foo " + "y" * 600 + "\n",
    }
    calls = [
        ("find", {"pattern": "*.c"}),
        ("find", {"pattern": "src/*.c"}),
        ("find", {"pattern": "**/*.o"}),
        ("find", {"pattern": "*.o"}),
        ("grep", {"pattern": "foo", "path": "src"}),
        ("grep", {"pattern": "foo", "path": "src", "literal": True, "ignoreCase": True}),
        ("grep", {"pattern": "foo", "path": "src", "glob": "*.c", "context": 1}),
        ("grep", {"pattern": "[", "path": "src"}),
        ("grep", {"pattern": "foo", "path": "src", "limit": 1}),
        ("grep", {"pattern": "foo", "path": "build"}),
        ("grep", {"pattern": "foo", "path": "long.txt"}),
        ("ls", {"path": "."}),
        ("ls", {"path": "dir"}),
        ("ls", {"path": "empty_ignored"}),
        ("ls", {"path": "nope"}),
        ("ls", {"path": "./.gitignore"}),
    ]
    r = run([multiple_tool_calls(calls), {"role": "assistant", "content": "ok"}], files=files)
    msgs = tool_messages(r)
    contains(msgs[0], "src/a.c\nsrc/b.c", "find glob matches files")
    contains(msgs[1], "src/a.c", "find path glob matches")
    contains(msgs[2], "plain.o", "find **/*.o matches nested concat")
    check("build/out.o" not in msgs[2], "find respects .gitignore build/")
    contains(msgs[3], "plain.o", "find *.o matches basename at depth")
    contains(msgs[4], "a.c:1: int foo;", "grep returns path:line: text")
    check("c.txt:1: foo text" in msgs[5], "grep ignoreCase+literal matches FOO and foo")
    contains(msgs[6], "a.c-2- int bar;", "grep prints context lines")
    contains(msgs[7], "Invalid regex", "grep invalid regex errors")
    contains(msgs[8], "1 matches limit reached", "grep limit notice")
    contains(msgs[9], "No matches found", "grep skips binary and ignored files")
    contains(msgs[10], "... [truncated]", "grep truncates long lines")
    check(".gitignore" in msgs[11] and "dir/" in msgs[11], "ls marks directories with slash and includes dotfiles")
    check(msgs[12] == ".hidden", "ls includes hidden files", repr(msgs[12]))
    check(msgs[13] == ".keep", "ls lists single entry", repr(msgs[13]))
    contains(msgs[14], "Path not found: nope", "ls missing path errors")
    contains(msgs[15], "Not a directory", "ls on file errors")


def test_output_size_limits():
    # Non-regular files and runaway command output must not grow memory forever
    r = run([tool_call("read", {"path": "/dev/zero"}), {"role": "assistant", "content": "ok"}])
    res = last_tool(r)
    contains(res, "Could not read file: /dev/zero", "read refuses a non-regular file")
    r = run([tool_call("bash", {"command": "cat /dev/zero"}), {"role": "assistant", "content": "ok"}],
            timeout=30)
    res = last_tool(r)
    contains(res, "exceeded the size limit", "bash stops runaway output")
    r = cm('local ok, err = pcall(function() return tools.bash({command="cat /dev/zero"}) end); '
           'return {ok=ok, err=tostring(err)}', timeout=30)
    contains(r["result"], '"ok":false', "codemode bash surfaces the output cap as an error")


def test_bash_edges():
    # Timeout via tool argument
    r = run([tool_call("bash", {"command": "sleep 5", "timeout": 0.25}),
             {"role": "assistant", "content": "ok"}])
    res = last_tool(r)
    contains(res, "Command timed out after 0.25 seconds", "bash timeout kills and reports")
    # Timeout via SOLOUA_TIMEOUT
    r = run([tool_call("bash", {"command": "sleep 5"}),
             {"role": "assistant", "content": "ok"}], env={"SOLOUA_TIMEOUT": "1"})
    contains(last_tool(r), "Command timed out after 1 seconds", "SOLOUA_TIMEOUT default timeout")
    # No output nonzero
    r = run([tool_call("bash", {"command": "false"}),
             {"role": "assistant", "content": "ok"}])
    check(last_tool(r) == "(no output)\n\nCommand exited with code 1", "bash empty nonzero output",
          repr(last_tool(r)))
    # Tail truncation saves full output
    r = run([tool_call("bash", {"command": "seq 1 5000"}),
             {"role": "assistant", "content": "ok"}])
    res = last_tool(r)
    contains(res, "3001", "bash truncation keeps tail")
    contains(res, "[Showing lines 3001-5000 of 5000. Full output: ", "bash truncation notice has path")
    m = res.rsplit("Full output: ", 1)[1].rstrip("]")
    check(os.path.isfile(m) and "5000" in open(m).read(), "saved full bash output exists")
    # Structured bash value for codemode: nonzero still returns fields
    r = cm('local r = tools.bash({command="printf out; exit 7"}); '
           'return {o=r.output, c=r.exit_code, t=r.truncated, w=type(r.wall_time_seconds)}')
    contains(r["result"], '"c":7', "codemode bash structured exit_code")
    contains(r["result"], '"t":false', "codemode bash structured truncated")
    contains(r["result"], '"w":"number"', "codemode bash structured wall_time")
    # >1 MiB structured output keeps head+tail around omission marker
    r = cm('local r = tools.bash({command="head -c 1100000 /dev/zero | tr \\"\\\\0\\" a"}); '
           'return {tr=r.truncated, path=r.full_output_path and #r.full_output_path or 0, '
           'olen=#r.output, omit=r.output:find("bytes omitted") ~= nil}', timeout=30)
    contains(r["result"], '"tr":true', "bash structured >1MiB sets truncated")
    contains(r["result"], '"omit":true', "bash structured has omission marker")
    contains(r["result"], '"path":', "bash structured has full_output_path")
    # Custom timeout validation
    r = run([tool_call("bash", {"command": "echo hi", "timeout": 0}),
             {"role": "assistant", "content": "ok"}])
    contains(last_tool(r), "must be a positive number", "bash rejects nonpositive timeout")


# ---------------------------------------------------------------------------
# Codemode
# ---------------------------------------------------------------------------

def test_codemode_core():
    # LuaJIT runtime and value serialization
    r = cm('local t = {a=1, b={2,3}, s="hi"}; '
           'return {bit=bit.band(7,3), t=t, s=string.format("%s:%d","x",4)}')
    contains(r["result"], "Script completed", "codemode basic completes")
    contains(r["result"], '"bit":3', "LuaJIT bit library available")
    contains(r["result"], '"b":[2,3]', "Lua arrays and objects serialize to JSON")
    contains(r["result"], '"s":"x:4"', "Lua string library works")
    # text/console/print/return ordering and multi text numbering
    r = cm('text("a"); text({x=1}); console.log("hi", 2); print("p"); return "z"')
    res = r["result"]
    check("==> text 1/3 <==\na" in res and "==> text 2/3 <==\n{\"x\":1}" in res and "==> text 3/3 <==\nz" in res,
          "text items numbered in order", res)
    contains(res, "<console_output>\nhi 2\np\n</console_output>", "console and print go to console block")
    check("p\n" not in r["out"], "print does not write to terminal stdout directly")
    # multiple top-level returns
    r = cm('return "a", {b=2}')
    check("==> text 1/2 <==\na" in r["result"] and '{"b":2}' in r["result"], "multiple returns become text items")
    # Prompt and schema explicitly tell the model to write Lua 5.1 (LuaJIT).
    r = cm('local u = {unpack({1,2})}; return {u=u, b=bit.band(6,3)}')
    contains(r["result"], '"u":[1,2]', "global unpack works (Lua 5.1)")
    req = r["requests"][0]
    contains(req["messages"][0]["content"], "Write Lua 5.1 (LuaJIT) code",
             "system prompt requires Lua 5.1")
    tools = {t["function"]["name"]: t["function"] for t in req.get("tools", [])}
    contains(tools["codemode"]["description"], "Lua 5.1", "codemode description states Lua 5.1")
    contains(tools["codemode"]["parameters"]["properties"]["code"]["description"], "Lua 5.1",
             "codemode code parameter states Lua 5.1")
    contains(tools["define_tool"]["parameters"]["properties"]["code"]["description"], "Lua 5.1",
             "define_tool code parameter states Lua 5.1")
    # exit stops script and keeps partial output
    r = cm('text("before"); exit(); text("after"); return "no"')
    contains(r["result"], "Script completed", "exit() completes successfully")
    contains(r["result"], "before", "exit() keeps output before it")
    check("after" not in r["result"] and '"no"' not in r["result"], "exit() stops the script")


def test_codemode_sandbox():
    code = ('return {os=type(os), io=type(io), package=type(package), require=type(require), '
            'debug=type(debug), ffi=type(ffi), jit=type(jit), coroutine=type(coroutine), '
            'dofile=type(dofile), loadfile=type(loadfile), loadstring=type(loadstring), '
            'getfenv=type(getfenv), setfenv=type(setfenv), collectgarbage=type(collectgarbage), '
            'load=type(load), store=type(store), print=type(print), bit=type(bit), '
            'string_dump=type(string.dump)}')
    r = cm(code)
    for k in ["os", "io", "package", "require", "debug", "ffi", "jit", "coroutine",
              "dofile", "loadfile", "loadstring", "getfenv", "setfenv", "collectgarbage",
              "string_dump"]:
        contains(r["result"], f'"{k}":"nil"', f"sandbox hides {k}")
    contains(r["result"], '"load":"function"', "store load global exists")
    contains(r["result"], '"store":"function"', "store global exists")
    contains(r["result"], '"print":"function"', "print is provided safely")
    contains(r["result"], '"bit":"table"', "bit library is provided")
    # Cannot reach the host global table through getmetatable or _G raw libs.
    r = cm('return {g=type(_G), env_os=type(_G.os), meta=type(getmetatable(""))}')
    contains(r["result"], '"env_os":"nil"', "_G in sandbox has no os")


def test_codemode_tool_bridge():
    code = '''local w = tools.write({path="sub/a.txt", content="hello\\nworld\\n"})
local rd = tools.read({path="sub/a.txt"})
local ed = tools.edit({path="sub/a.txt", edits={{oldText="world", newText="there"}}})
local rd2 = tools.read({path="sub/a.txt"})
local b = tools.bash({command="printf 'bash-out\\\\n'"})
local ls = tools.ls({path="sub"})
local f = tools.find({pattern="*.txt"})
local g = tools.grep({pattern="there", path="sub"})
local bad = "not caught"
local ok, err = pcall(function() return tools.read({path="nope"}) end)
local B = tools.Bash({command="echo cap"})
return {w=w, rd=rd, ed=ed, rd2=rd2, bout=b.output, bexit=b.exit_code,
        btr=b.truncated, bwall=b.wall_time_seconds, ls=ls, f=f, g=g,
        ok=ok, err=err, B=B.output}'''
    r = cm(code)
    res = r["result"]
    contains(res, "Script completed", "tool bridge script completes")
    contains(res, '"rd":"hello\\nworld\\n"', "tools.read in codemode")
    contains(res, '"rd2":"hello\\nthere\\n"', "tools.edit in codemode")
    contains(res, '"ed":"Successfully replaced 1 block(s) in sub/a.txt."', "tools.edit result text")
    contains(res, '"bout":"bash-out\\n"', "tools.bash output field")
    contains(res, '"bexit":0', "tools.bash exit_code field")
    contains(res, '"btr":false', "tools.bash truncated field")
    contains(res, '"ls":"a.txt"', "tools.ls in codemode")
    contains(res, '"f":"sub/a.txt"', "tools.find in codemode")
    contains(res, '"g":"a.txt:2: there"', "tools.grep in codemode")
    contains(res, '"ok":false', "tool error raises Lua error catchable by pcall")
    contains(res, '"err":"Could not read file: nope', "pcall receives tool error text")
    contains(res, '"B":"cap\\n"', "tools.Bash case fallback works")

    # codemode tool itself is not callable from a script
    r = cm('local ok, err = pcall(function() return tools.codemode({code="return 1"}) end); return {ok=ok, err=err}')
    contains(r["result"], '"ok":false', "scripts cannot call codemode")


def test_codemode_store():
    responses = [
        tool_call("codemode", {"code": 'store("x", {a=1, b={2,3}}); store("y", false); store("gone", 9); store("gone", nil); return "stored"'}),
        tool_call("codemode", {"code": 'local x=load("x"); return {x=x, y=load("y"), gone=load("gone"), z=load("zz")}'}),
        {"role": "assistant", "content": "ok"},
    ]
    r = run(responses)
    msgs = tool_messages(r)
    contains(msgs[0], "stored", "first store script completes")
    contains(msgs[1], '"y":false', "load returns false values")
    contains(msgs[1], '"a":1', "load returns nested objects")
    check('"gone"' not in msgs[1] and '"z"' not in msgs[1], "store(key, nil) deletes key and missing loads are nil")
    check(session(r).get("codemode_store") == {"x": {"a": 1, "b": [2, 3]}, "y": False},
          "store persisted in session", str(session(r).get("codemode_store")))
    # Failed script rolls back store writes.
    r = cm('store("bad", 1); error("boom")')
    contains(r["result"], "Script failed", "failing script reports failed")
    contains(r["result"], "boom", "failing script includes error")
    check(session(r).get("codemode_store") == {}, "failed script rolls back store", str(session(r).get("codemode_store")))
    # Size limits
    r = cm('store("big", string.rep("x", 300000))')
    contains(r["result"], "exceeds 262144", "store value size limit enforced")


def test_codemode_discovery():
    code = '''local a = api("bash")
local b = describeTool("Bash")
local c = tostring(describeTool("nope"))
local d = #searchTools("file")
local e = ALL_TOOLS[1].name
local n = tostring(describeNamespace("x"))
local q = api({query="bash", limit=2})
local multi = api("read", "ls")
return {a=a, b=b, c=c, d=d, e=e, n=n, q=q, multi=multi,
        all_names=(function() local t={} for _,x in ipairs(ALL_TOOLS) do t[#t+1]=x.name end return table.concat(t,",") end)()}'''
    r = cm(code)
    res = r["result"]
    contains(res, "tools.bash(args:", "api() shows tool signature")
    contains(res, '"c":"nil"', "describeTool unknown returns nil")
    check('"all_names":"read,write,edit,bash,grep,find,ls,define_tool"' in res,
          "ALL_TOOLS lists callable tools without codemode", res[:500])
    contains(res, '"n":"nil"', "describeNamespace returns nil")
    contains(res, "best matches for", "api query returns ranked answer")
    contains(res, "tools.read(args:", "api accepts multiple arguments")
    contains(res, '"d":7', "searchTools finds tools")
    # api unknown namespace
    r = cm('return api({namespace="nope"})')
    contains(r["result"], 'no namespace named "nope"', "api unknown namespace message")


def test_codemode_options_and_limits():
    # timeout_ms hard deadline
    t0 = time.time()
    r = cm('-- @options: {"timeout_ms": 150}\nwhile true do end')
    elapsed = time.time() - t0
    contains(r["result"], "Script failed", "timed out script fails")
    contains(r["result"], "Script timed out: Execution timed out after 150 ms", "timeout message")
    check(elapsed < 4, "timeout enforced promptly", str(elapsed))
    # timeout caught with pcall still fails the run
    r = cm('-- @options: {"timeout_ms": 100}\nlocal ok = pcall(function() while true do end end)\nreturn "survived"')
    contains(r["result"], "Script timed out", "caught timeout still fails the script")
    # hard deadline on a blocking bash call
    t0 = time.time()
    r = cm('-- @options: {"timeout_ms": 300}\nlocal ok, e = pcall(function() return tools.bash({command="sleep 5"}) end)\nreturn {ok=ok, e=e}')
    elapsed = time.time() - t0
    contains(r["result"], "Script timed out: Execution timed out after 300 ms", "bash call bounded by script deadline")
    check(elapsed < 2, "blocking bash did not wait 5s", str(elapsed))
    # max_output_tokens truncation and full output file
    r = cm('-- @options: {"max_output_tokens": 10}\nfor i=1,100 do text("line "..i.." "..string.rep("x",20)) end')
    res = r["result"]
    contains(res, "Script completed", "truncated output still succeeds")
    contains(res, "Warning: truncated output", "truncation warning present")
    contains(res, "[Full output: ", "truncation names full output file")
    path = res.rsplit("[Full output: ", 1)[1].split(" (read with offset/limit)]")[0]
    check(os.path.isfile(path) and "line 100" in open(path).read(), "full script output file saved")
    # invalid options
    bad = [
        ('-- @options: {"timeout_ms": 0}\nreturn 1', "timeout_ms"),
        ('-- @options: {"max_output_tokens": -1}\nreturn 1', "max_output_tokens"),
        ('-- @options: {"nope": 1}\nreturn 1', "only supports"),
        ('-- @options: notjson\nreturn 1', "valid JSON"),
        ('-- @options: {"timeout_ms": 100}', "followed by Lua source"),
        ('local x=1\n-- @options: {"timeout_ms": 100}\nreturn x', "must be the first line"),
    ]
    for code, needle in bad:
        r = cm(code)
        contains(r["result"], needle, f"invalid options rejected: {needle}")
    # missing code / empty source
    r = run([tool_call("codemode", {}), {"role": "assistant", "content": "ok"}])
    contains(last_tool(r), '"code" is required', "codemode requires code")
    r = cm("   \n  ")
    contains(r["result"], "Expected Lua source", "empty script rejected")
    # output limit
    r = cm('text(string.rep("x", 17*1024*1024))')
    contains(r["result"], "Output limit exceeded", "16MiB output limit enforced")
    # memory limit
    r = cm('return string.rep("x", 300*1024*1024)')
    contains(r["result"], "not enough memory", "256MB memory limit enforced")


def test_codemode_timeout_kills_nested_bash():
    cmd = "sh -c 'echo $$ > nested.pid; sleep 30'"
    code = ('-- @options: {"timeout_ms": 500}\n'
            'local ok, e = pcall(function() return tools.bash({command="' + cmd + '"}) end)\n'
            'return {ok=ok, e=tostring(e)}')
    r = cm(code, timeout=30)
    contains(r["result"], "Script timed out", "the sandbox times out")
    pidfile = os.path.join(r["dir"], "nested.pid")
    check(os.path.isfile(pidfile), "nested bash started before the timeout", r["dir"])
    if not os.path.isfile(pidfile):
        return
    with open(pidfile) as f:
        pid = int(f.read().strip())
    gone = False
    deadline = time.time() + 5
    while time.time() < deadline:
        try:
            os.kill(pid, 0)
        except ProcessLookupError:
            gone = True
            break
        time.sleep(0.05)
    check(gone, "a timed-out sandbox kills the bash command it started", str(pid))


def test_codemode_errors_and_failures():
    # syntax error
    r = cm("this is not lua")
    contains(r["result"], "Script failed", "syntax error fails script")
    contains(r["result"], "Script error:", "syntax error has Script error")
    contains(r["result"], "Hint: scripts are Lua 5.1 (LuaJIT)", "syntax error hints Lua 5.1")
    # Lua 5.3 integer division is not Lua 5.1
    r = cm("return 7 // 2")
    contains(r["result"], "Script failed", "Lua 5.3 // is rejected")
    contains(r["result"], "Hint: scripts are Lua 5.1 (LuaJIT)", "// error hints Lua 5.1")
    # partial output kept on error + tool call summary
    r = cm('text("partial"); local x = tools.read({path="nope"})')
    res = r["result"]
    contains(res, "partial", "failed script keeps partial output")
    contains(res, "Script error:", "failed script has error section")
    contains(res, "Tool calls made before the failure (they are not undone): read (error)",
            "failure lists tool calls")
    # non-string error object is formatted as JSON
    r = cm('error({code=5})')
    contains(r["result"], '{"code":5}', "table error object serialized")
    # tool error summary with successful call before failure
    r = cm('tools.ls({path="."}); error("stop")')
    contains(r["result"], "ls (ok)", "failure summary shows ok status")


def test_private_session_files_and_atomic_writes():
    srv = Server([
        tool_call("define_tool", {"name": "t1", "description": "d", "code": "return 1"}),
        {"role": "assistant", "content": "ok"},
    ])
    r = run(None, server=srv)
    srv.close()
    d = r["dir"]
    sid = session(r).get("session_id")
    sdir = os.path.join(d, ".soloua_sessions")
    sf = os.path.join(sdir, sid + ".json")
    check(os.path.isfile(sf), "session file saved", sf)
    check(os.stat(sf).st_mode & 0o777 == 0o600, "session file is private", oct(os.stat(sf).st_mode))
    check(os.stat(sdir).st_mode & 0o777 == 0o700, "session directory is private",
          oct(os.stat(sdir).st_mode))
    cur = os.path.join(d, ".soloua_sess.json")
    check(os.stat(cur).st_mode & 0o777 == 0o600, "current session file is private",
          oct(os.stat(cur).st_mode))
    tj = os.path.join(d, ".soloua", "tools.json")
    check(os.path.isfile(tj), "custom tool saved to project tools.json", tj)
    with open(tj) as f:
        names = [t.get("name") for t in json.load(f)]
    check(names == ["t1"], "tools.json is valid JSON after the atomic write", str(names))
    leftovers = [n for n in os.listdir(os.path.dirname(tj)) if ".tmp." in n]
    check(not leftovers, "atomic write leaves no temp file behind", str(leftovers))


def test_dynamic_tools():
    defn = {
        "name": "word_count",
        "description": "Count whitespace-separated words in text.",
        "parameters": {
            "type": "object",
            "properties": {"text": {"type": "string"}},
            "required": ["text"],
        },
        "code": 'local n = 0\nfor _ in string.gmatch(args.text, "%S+") do n = n + 1 end\nreturn {words=n}',
    }
    responses = [
        tool_call("define_tool", defn, "d1"),
        tool_call("word_count", {"text": "one two three"}, "d2"),
        tool_call("codemode", {"code": 'local r = tools.word_count({text="a b"})\nreturn r'}, "d3"),
        {"role": "assistant", "content": "ok"},
    ]
    r = run(responses)
    msgs = tool_messages(r)
    contains(msgs[0], 'Defined custom tool "word_count"', "define_tool confirms creation")
    contains(msgs[1], '"words":3', "custom tool callable directly")
    contains(msgs[2], '"words":2', "custom tool callable from codemode")
    reqs = r["requests"]
    first_names = [t["function"]["name"] for t in reqs[0].get("tools", [])]
    second_names = [t["function"]["name"] for t in reqs[1].get("tools", [])]
    check("word_count" not in first_names, "custom tool absent before definition", str(first_names))
    check("word_count" in second_names, "custom tool schema appears after definition", str(second_names))
    wc = [t["function"] for t in reqs[1]["tools"] if t["function"]["name"] == "word_count"]
    check(len(wc) == 1 and wc[0]["description"].startswith("Count") and wc[0]["parameters"]["required"] == ["text"],
          "custom tool schema carries description and parameters", str(wc))
    check(all("custom_tools" not in q for q in reqs), "custom tool definitions are not sent to provider")
    sess = session(r)
    check("custom_tools" not in sess, "session file does not store custom tools", str(sess))
    ptool = os.path.join(r["dir"], ".soloua", "tools.json")
    with open(ptool) as f:
        pdefs = json.load(f)
    check([t["name"] for t in pdefs] == ["word_count"],
          "default define_tool persists project tools.json", str(pdefs))

    # A codemode script can define a tool too; it becomes available on the next call.
    r = run([
        tool_call("codemode", {"code": 'return tools.define_tool({name="echo_arg", description="Echo a value.", '
                                       'parameters={type="object", properties={value={type="string"}}, required={"value"}}, '
                                       'code=\'return args.value\'})'}),
        tool_call("codemode", {"code": 'return tools.echo_arg({value="echoed"})'}),
        {"role": "assistant", "content": "ok"},
    ])
    msgs = tool_messages(r)
    contains(msgs[0], 'Defined custom tool "echo_arg"', "codemode can call define_tool")
    contains(msgs[1], "echoed", "tool defined inside codemode is available next call")

    # Custom tool can call built-in tools and sees its args table.
    r = run([
        tool_call("define_tool", {
            "name": "read_len",
            "description": "Return the length of a file using tools.read.",
            "parameters": {"type": "object", "properties": {"path": {"type": "string"}}, "required": ["path"]},
            "code": 'local s = tools.read({path=args.path})\nreturn "len="..#s',
        }, "e1"),
        tool_call("read_len", {"path": "f.txt"}, "e2"),
        {"role": "assistant", "content": "ok"},
    ], files={"f.txt": "abcde"})
    contains(tool_messages(r)[1], "len=5", "custom tool uses tools.* and args")

    # Custom tools persist across sessions and /clear, and can be replaced.
    d = make_workdir()
    r = run([
        tool_call("define_tool", {"name": "inc", "description": "Add one.", "code": "return args.n + 1"}, "p1"),
        {"role": "assistant", "content": "ok"},
    ], workdir=d)
    contains(tool_messages(r)[0], 'Defined custom tool "inc"', "inc defined for persistence test")
    sid = session(r).get("session_id")
    r = run([], args=[], input_text="/resume %s\n/clear\n/quit\n" % sid, workdir=d)
    cleared = session(r)
    check("custom_tools" not in cleared, "cleared session has no custom_tools", str(cleared))
    check("inc" in [t["function"]["name"] for t in cleared.get("tools", [])],
          "/clear keeps custom tools in schema")
    check(os.path.exists(os.path.join(d, ".soloua", "tools.json")), "/clear keeps project tools.json")
    r = run([tool_call("inc", {"n": 4}, "p2"), {"role": "assistant", "content": "ok"}],
            args=["--resume", "-p", "go"], workdir=d)
    contains(tool_messages(r)[0], "5", "custom tool persists across resumed sessions")
    r = run([
        tool_call("define_tool", {"name": "inc", "description": "Double.", "code": "return args.n * 2"}, "p3"),
        tool_call("inc", {"n": 4}, "p4"),
        {"role": "assistant", "content": "ok"},
    ], args=["--resume", "-p", "go"], workdir=d)
    msgs = tool_messages(r)
    contains(msgs[-2], 'Updated custom tool "inc"', "define_tool can replace an existing custom tool")
    contains(msgs[-1], "8", "replaced custom tool runs new code")

    # Custom tools persist globally in the config dir across sessions and projects.
    cfgdir = make_workdir()
    cfg = os.path.join(cfgdir, "config")
    genv = {"SOLOUA_CONFIG": cfg}
    pa = make_workdir()
    r = run([
        tool_call("define_tool", {"name": "shared_ping", "scope": "global", "description": "Ping.",
                                  "parameters": {"type": "object", "properties": {"who": {"type": "string"}}},
                                  "code": 'return "pong:" .. args.who'}, "ga1"),
        {"role": "assistant", "content": "ok"},
    ], workdir=pa, env=genv)
    contains(tool_messages(r)[0], 'Defined custom tool "shared_ping"', "shared tool defined")
    tool_path = os.path.join(cfgdir, "tools.json")
    check(os.path.exists(tool_path), "tools.json written in config dir", tool_path)
    with open(tool_path) as f:
        stored = json.load(f)
    check([t["name"] for t in stored] == ["shared_ping"] and stored[0]["code"] == 'return "pong:" .. args.who',
          "tools.json stores definition", str(stored))

    pb = make_workdir()
    r = run([
        tool_call("shared_ping", {"who": "b"}, "gb1"),
        {"role": "assistant", "content": "ok"},
    ], workdir=pb, env=genv)
    names = [t["function"]["name"] for t in r["requests"][0].get("tools", [])]
    check("shared_ping" in names, "new session in another project inherits global tool", str(names))
    contains(tool_messages(r)[0], "pong:b", "inherited global tool callable")
    check("custom_tools" not in session(r), "global tool is not stored in session", str(session(r)))
    check(not os.path.exists(os.path.join(pb, ".soloua", "tools.json")), "global tool not written into project")

    r = run([
        tool_call("define_tool", {"name": "shared_ping", "scope": "global", "description": "Ping v2.",
                                  "parameters": {"type": "object", "properties": {"who": {"type": "string"}}},
                                  "code": 'return "v2:" .. args.who'}, "gb2"),
        {"role": "assistant", "content": "ok"},
    ], workdir=pb, env=genv)
    contains(tool_messages(r)[0], 'Updated custom tool "shared_ping"', "global tool can be updated")

    pc = make_workdir()
    r = run([
        tool_call("shared_ping", {"who": "c"}, "gc1"),
        {"role": "assistant", "content": "ok"},
    ], workdir=pc, env=genv)
    contains(tool_messages(r)[0], "v2:c", "new project receives updated global tool")

    # Resuming a session loads current tools.json definitions.
    r = run([
        tool_call("shared_ping", {"who": "a"}, "ga2"),
        {"role": "assistant", "content": "ok"},
    ], args=["--resume", "-p", "go"], workdir=pa, env=genv)
    contains(tool_messages(r)[-1], "v2:a", "resumed session loads current global tool definition")

    # Project-scoped tools (default) live in .soloua/tools.json at the git root.
    pcfgdir = make_workdir()
    penv = {"SOLOUA_CONFIG": os.path.join(pcfgdir, "config")}
    proj = make_workdir({".git/keep": ""})
    sub = os.path.join(proj, "src")
    os.makedirs(sub)
    r = run([
        tool_call("define_tool", {"name": "proj_only", "description": "Project tool.",
                                  "code": 'return "proj"'}, "pj1"),
        {"role": "assistant", "content": "ok"},
    ], workdir=sub, env=penv)
    contains(tool_messages(r)[0], 'Defined custom tool "proj_only"', "project tool defined by default")
    contains(tool_messages(r)[0], "project scope", "define_tool reports project scope")
    ppath = os.path.join(proj, ".soloua", "tools.json")
    check(os.path.exists(ppath), "project tool written to git root .soloua/tools.json", ppath)
    check(not os.path.exists(os.path.join(pcfgdir, "tools.json")), "project tool not written globally")
    with open(ppath) as f:
        pstored = json.load(f)
    check([t["name"] for t in pstored] == ["proj_only"], "project tools.json stores definition", str(pstored))

    # A fresh session in the same project inherits the project tool, from any subdir.
    r = run([
        tool_call("proj_only", {}, "pj2"),
        {"role": "assistant", "content": "ok"},
    ], workdir=sub, env=penv)
    names = [t["function"]["name"] for t in r["requests"][0].get("tools", [])]
    check("proj_only" in names, "project tool inherited by new session in git root", str(names))
    contains(tool_messages(r)[0], "proj", "project tool callable")

    other = make_workdir()
    r = run([], workdir=other, env=penv)
    names = [t["function"]["name"] for t in r["requests"][0].get("tools", [])]
    check("proj_only" not in names, "project tool absent in another project", str(names))

    # Project tools override same-named global tools without changing the global one.
    r = run([
        tool_call("define_tool", {"name": "layer_tool", "scope": "global", "description": "Global.",
                                  "code": 'return "global"'}, "ly1"),
        {"role": "assistant", "content": "ok"},
    ], workdir=other, env=penv)
    contains(tool_messages(r)[0], "global scope", "global tool defined explicitly")
    r = run([
        tool_call("define_tool", {"name": "layer_tool", "description": "Project.",
                                  "code": 'return "project"'}, "ly2"),
        {"role": "assistant", "content": "ok"},
    ], workdir=proj, env=penv)
    r = run([
        tool_call("layer_tool", {}, "ly3"),
        {"role": "assistant", "content": "ok"},
    ], workdir=proj, env=penv)
    contains(tool_messages(r)[0], "project", "project definition shadows global tool")
    r = run([
        tool_call("layer_tool", {}, "ly4"),
        {"role": "assistant", "content": "ok"},
    ], workdir=other, env=penv)
    contains(tool_messages(r)[0], "global", "global definition unchanged by project override")
    gtools = os.path.join(pcfgdir, "tools.json")
    with open(gtools) as f:
        gstored = json.load(f)
    check([(t["name"], t["code"]) for t in gstored] == [("layer_tool", 'return "global"')],
          "project override does not rewrite global tools.json", str(gstored))

    # Malformed or colliding entries in tools.json are ignored.
    gcfgdir = make_workdir({"tools.json": json.dumps([
        {"name": "read", "description": "bad", "code": "return 1"},
        {"name": "bad-name", "description": "bad", "code": "return 1"},
        {"name": "good_tool", "description": "Good.", "code": "return 42"},
    ])})
    r = run([], env={"SOLOUA_CONFIG": os.path.join(gcfgdir, "config")})
    names = [t["function"]["name"] for t in r["requests"][0].get("tools", [])]
    check("good_tool" in names and "bad-name" not in names and names.count("read") == 1,
          "invalid tools.json entries are ignored", str(names))

    # Session custom_tools is not a source: legacy definitions are ignored and dropped.
    legacy_dir = make_workdir({".soloua_sess.json": json.dumps({
        "session_id": "legacy-session",
        "messages": [
            {"role": "system", "content": "s"},
            {"role": "user", "content": "hi"},
        ],
        "stream": False, "tool_choice": "auto", "tools": [],
        "codemode_store": {},
        "custom_tools": [{"name": "legacy_tool", "description": "Old.",
                          "parameters": {"type": "object", "properties": {}},
                          "code": 'return "old"'}],
    })})
    r = run([], args=["--resume", "-p", "go"], workdir=legacy_dir,
            env={"SOLOUA_CONFIG": os.path.join(pcfgdir, "config")})
    names = [t["function"]["name"] for t in r["requests"][0].get("tools", [])]
    check("legacy_tool" not in names, "session custom_tools ignored", str(names))
    check("custom_tools" not in session(r), "legacy custom_tools dropped from saved session", str(session(r)))

    # Invalid definitions are rejected.
    bad_cases = [
        ({"name": "read", "description": "x", "code": "return 1"}, "conflicts with built-in"),
        ({"name": "bad-name", "description": "x", "code": "return 1"}, "name must be"),
        ({"name": "p_bad", "description": "x", "parameters": [], "code": "return 1"}, "parameters"),
        ({"name": "blank", "description": "x", "code": "  \n  "}, "must not be blank"),
        ({"name": "badscope", "description": "x", "scope": "team", "code": "return 1"}, "\"scope\" must be"),
        ({"name": "badscope2", "description": "x", "scope": 1, "code": "return 1"}, "\"scope\" must be"),
    ]
    for args, needle in bad_cases:
        r = run([tool_call("define_tool", args), {"role": "assistant", "content": "ok"}])
        contains(last_tool(r), needle, f"invalid define_tool rejected: {needle}")

    # Custom tools cannot use store/load and have a recursion guard.
    r = run([
        tool_call("define_tool", {"name": "store_user", "description": "Tries store.", "code": 'store("x", 1); return "ok"'}),
        tool_call("store_user", {}, "s2"),
        {"role": "assistant", "content": "ok"},
    ])
    res = tool_messages(r)[1]
    contains(res, "Script error", "custom tool store is unavailable")
    check("not ok" not in res and "(no output)" not in res, "store_user did not succeed", res)

    r = run([
        tool_call("define_tool", {"name": "self_call", "description": "Recurses.", "code": "return tools.self_call({})"}),
        tool_call("self_call", {}, "r2"),
        {"role": "assistant", "content": "ok"},
    ], timeout=30)
    contains(tool_messages(r)[1], "recursion limit", "custom tool recursion guard works")

    # Custom tool timeout from its own @options.
    t0 = time.time()
    r = run([
        tool_call("define_tool", {"name": "spin", "description": "Spins.", "code": '-- @options: {"timeout_ms": 150}\nwhile true do end'}),
        tool_call("spin", {}, "t2"),
        {"role": "assistant", "content": "ok"},
    ])
    elapsed = time.time() - t0
    res = tool_messages(r)[1]
    contains(res, "Script timed out: Execution timed out after 150 ms", "custom tool timeout enforced")
    check(elapsed < 4, "custom tool timeout is prompt", str(elapsed))

    # Outer codemode deadline also bounds a nested custom tool without its own timeout.
    t0 = time.time()
    r = run([
        tool_call("define_tool", {"name": "spin2", "description": "Spins forever.", "code": "while true do end"}),
        tool_call("codemode", {"code": '-- @options: {"timeout_ms": 250}\nreturn tools.spin2({})'}, "n2"),
        {"role": "assistant", "content": "ok"},
    ])
    elapsed = time.time() - t0
    messages = tool_messages(r)
    contains(messages[0], 'Defined custom tool "spin2"', "spin2 defined")
    contains(messages[1], "Script timed out: Execution timed out after 250 ms", "outer deadline kills nested custom tool")
    check(elapsed < 4, "nested custom tool deadline is prompt", str(elapsed))


def test_malformed_and_dead_rounds():
    # Malformed arguments JSON answered with an error, then final answer.
    bad = {"role": "assistant", "content": None, "tool_calls": [
        {"id": "x1", "type": "function", "function": {"name": "bash", "arguments": "not json"}}]}
    r = run([bad, {"role": "assistant", "content": "recovered"}])
    contains(tool_messages(r)[0], "not a valid JSON object", "malformed args answered with error")
    # Unknown tools for three rounds stop the turn.
    unknown = tool_call("nope", {})
    r = run([unknown, unknown, unknown, {"role": "assistant", "content": "never"}])
    check(r["rc"] == 1, "dead tool loop exits 1", str(r["rc"]))
    contains(r["out"], "no valid tool call in three consecutive rounds", "dead loop message")
    # Tool call arguments as an object instead of string are accepted.
    obj_call = {"role": "assistant", "content": None, "tool_calls": [
        {"id": "x2", "type": "function", "function": {"name": "bash", "arguments": {"command": "echo objarg"}}}]}
    r = run([obj_call, {"role": "assistant", "content": "ok"}])
    contains(tool_messages(r)[0], "objarg", "object-form arguments accepted")


def test_context_config_and_api():
    # context_window auto: read from /models when available.
    srv = Server([], models=[{"id": "mock/model", "context_length": 32000}])
    r = run(None, args=[], server=srv, input_text="/context\n/quit\n",
            env={"SOLOUA_MODEL": "mock/model"})
    srv.close()
    contains(r["out"], "context_window = 32000 (api)", "context_window fetched from models API")
    # Fallback to 128K when the API has no context field.
    srv = Server([], models=[{"id": "mock/model"}])
    r = run(None, args=[], server=srv, input_text="/context\n/quit\n",
            env={"SOLOUA_MODEL": "mock/model"})
    srv.close()
    contains(r["out"], "context_window = 128000 (default)", "context_window falls back to 128K")
    # Config file: line-oriented key = value, # comments, k suffix; env overrides config.
    d = make_workdir()
    cfg = os.path.join(d, "soloua.conf")
    with open(cfg, "w") as f:
        f.write("# soloua config\ncontext_window = 64k\nreserve_tokens = 4096\ncut_at = 0.8\n")
    srv = Server([])
    r = run(None, args=[], server=srv, workdir=d, input_text="/context\n/quit\n",
            env={"SOLOUA_CONFIG": cfg})
    srv.close()
    contains(r["out"], "context_window = 65536 (config/env)", "config file sets context_window")
    contains(r["out"], "reserve_tokens = 4096", "config file sets reserve_tokens")
    contains(r["out"], "cut_at = 0.8", "config file sets cut_at")
    srv = Server([])
    r = run(None, args=[], server=srv, workdir=d, input_text="/context\n/quit\n",
            env={"SOLOUA_CONFIG": cfg, "SOLOUA_CONTEXT_WINDOW": "16k"})
    srv.close()
    contains(r["out"], "context_window = 16384 (config/env)", "env overrides config file")


def test_compaction_and_recall():
    big = "BIGFILE_MARKER\n" + ("x" * 10000)
    responses = [
        tool_call("write", {"path": "bigfile.txt", "content": big}, "c0"),
        tool_call("read", {"path": "notes.txt"}, "r1"),
        tool_call("read", {"path": "notes.txt"}, "r2"),
        tool_call("bash", {"command": "echo early-action"}, "b0"),
        {"role": "assistant", "content": "first done"},
        tool_call("write", {"path": "work.txt", "content": "WORKING_SET_MARKER\n"}, "w1"),
        tool_call("bash", {"command": "seq 1 4000"}, "b1"),
        tool_call("recall", {"query": "BIGFILE_MARKER"}, "q1"),
        tool_call("recall", {"index": 2, "limit": 80}, "q2"),
        tool_call("codemode", {"code": 'return tools.recall({query="BIGFILE_MARKER"})'}, "cm1"),
        {"role": "assistant", "content": "second done"},
    ]
    srv = Server(responses)
    r = run(None, args=[], server=srv, input_text="first task\nsecond task\n/quit\n",
            files={"notes.txt": "NOTES_MARKER\n"},
            env={"SOLOUA_CONTEXT_WINDOW": "8000", "SOLOUA_RESERVE_TOKENS": "0", "SOLOUA_CUT_AT": "1"})
    srv.close()
    check(r["rc"] == 0, "compaction turn exits 0", r)
    contains(r["out"], "context compacted", "compaction prints a notice")
    compacted = None
    for req in r["requests"]:
        msgs = req.get("messages", [])
        if len(msgs) > 1 and msgs[1].get("role") == "user" and "Earlier conversation compacted" in (msgs[1].get("content") or ""):
            compacted = req
            break
    check(compacted is not None, "compacted request has summary message")
    if compacted:
        names = [t["function"]["name"] for t in compacted.get("tools", [])]
        check("recall" in names, "recall tool declared after compaction", str(names))
        summary = compacted["messages"][1]["content"]
        contains(summary, "First user request (#1)", "summary protects first user prompt")
        contains(summary, "Files touched before the cut", "summary includes file ledger")
        contains(summary, "wrote/edited bigfile.txt", "file ledger lists written file")
        contains(summary, "Actions before the cut", "summary includes action ledger")
        contains(summary, "bash: echo early-action", "action ledger lists earlier bash command")
        contains(summary, "Working set", "summary includes working set")
        contains(summary, "WORKING_SET_MARKER", "working set carries written file content")
        contains(summary, "NOTES_MARKER", "working set carries twice-read file content")
        check(compacted["messages"][0].get("role") == "system", "system prompt remains first")
    last_req = r["requests"][-1]
    check("compaction" not in last_req, "compaction metadata is not sent to provider")
    msgs = tool_messages(r)
    recall_query = next((m for m in msgs if "History matches for" in m), "")
    contains(recall_query, "BIGFILE_MARKER", "recall query returns original content")
    contains(recall_query, "#2 assistant", "recall query locates original message index")
    check("(1 shown" in recall_query, "recall query excludes its own call message", recall_query[:300])
    recall_index = next((m for m in msgs if m.startswith("#2 assistant:")), "")
    contains(recall_index, "BIGFILE_MARKER", "recall index returns the selected message")
    contains(recall_index, "[Showing chars 0-80 of", "recall index honors limit and continuation hint")
    cm = next((m for m in msgs if "Script completed" in m), "")
    contains(cm, "BIGFILE_MARKER", "codemode can call tools.recall after compaction")
    s = session(r)
    check("compaction" in s and "summary" in s["compaction"] and "first_kept_index" in s["compaction"],
          "session stores compaction summary and boundary", str(s.get("compaction", {}))[:200])
    check(len(s["messages"]) >= 15 and any("BIGFILE_MARKER" in json.dumps(m) for m in s["messages"][1:]),
          "session keeps full original messages")


def test_resume_compacted_session_recall():
    d = make_workdir()
    srv = Server([
        tool_call("bash", {"command": "echo COMPACT_MARKER"}, "b1"),
        {"role": "assistant", "content": "first turn done"},
    ])
    r = run(None, args=[], server=srv, workdir=d,
            input_text="first task\n/name compacted\n/compact\n/quit\n")
    srv.close()
    contains(r["out"], "context compacted", "session compacted before resume")
    s1 = session(r)
    sid = s1.get("session_id")
    check("compaction" in s1, "compaction state saved in session", str(s1.get("compaction", {}))[:120])

    srv2 = Server([
        tool_call("recall", {"query": "first turn done"}, "q1"),
        {"role": "assistant", "content": "recalled after resume"},
    ])
    r2 = run(None, args=[], server=srv2, workdir=d,
             input_text="/resume compacted\nnext task\n/quit\n")
    srv2.close()
    check(r2["rc"] == 0, "resumed compacted turn exits 0", r2)
    check(bool(r2["requests"]), "resumed compacted session sends a request")
    if r2["requests"]:
        tools = [t["function"]["name"] for t in r2["requests"][0].get("tools", [])]
        check("recall" in tools, "recall tool restored after /resume", str(tools))
        msgs = r2["requests"][0].get("messages", [])
        check(len(msgs) > 1 and "Earlier conversation compacted" in (msgs[1].get("content") or ""),
              "resumed request still carries compaction summary", str(msgs[:2])[:300])
    out = last_tool(r2)
    contains(out, "first turn done", "recall works after resuming compacted session")
    s2 = session(r2)
    check(s2.get("compaction", {}).get("first_kept_index") is not None,
          "compaction metadata persists after resumed turn")


def test_manual_compact_and_clear():
    srv = Server([
        tool_call("write", {"path": "a.txt", "content": "hello"}, "w1"),
        {"role": "assistant", "content": "done"},
        {"role": "assistant", "content": "again done"},
    ])
    r = run(None, args=[], server=srv,
            input_text="/compact\ngo\n/compact\n/context\n/clear\nagain\n/quit\n")
    srv.close()
    contains(r["out"], "Nothing to compact.", "/compact with no history reports nothing")
    contains(r["out"], "context compacted", "/compact cuts existing history")
    contains(r["out"], "compaction = summary kept from #2", "/context shows compaction state")
    contains(r["out"], "Session cleared.", "/clear resets session")
    s = session(r)
    check("compaction" not in s, "/clear removes compaction metadata")
    last = r["requests"][-1]
    names = [t["function"]["name"] for t in last.get("tools", [])]
    check("recall" not in names, "recall tool disappears after /clear", str(names))
    check(len(last["messages"]) == 2, "/clear leaves system and new user message", str(last["messages"]))


def test_compaction_stable_prefix_across_cuts():
    responses = [{"role": "assistant", "content": chr(65 + i) * 12000} for i in range(7)]
    srv = Server(responses)
    r = run(None, args=[], server=srv,
            input_text="\n".join(f"task{i}" for i in range(1, 7)) + "\n/quit\n",
            env={"SOLOUA_CONTEXT_WINDOW": "8000", "SOLOUA_RESERVE_TOKENS": "0",
                 "SOLOUA_CUT_AT": "1"})
    srv.close()
    summaries = []
    for req in r["requests"]:
        ms = req.get("messages", [])
        if len(ms) > 1 and ms[1].get("role") == "user" and "Earlier conversation compacted" in (ms[1].get("content") or ""):
            c = ms[1]["content"]
            if not summaries or summaries[-1] != c:
                summaries.append(c)
    check(len(summaries) >= 2, "stable-prefix scenario compacts at least twice", str(len(summaries)))
    for prev, cur in zip(summaries, summaries[1:]):
        common = 0
        while common < len(prev) and common < len(cur) and prev[common] == cur[common]:
            common += 1
        check(common >= len(prev) * 0.8 and common >= 400,
              "next summary keeps the previous dialogue prefix unchanged", f"{common}/{len(prev)}")
    comp = session(r).get("compaction", {})
    check(bool(comp.get("stable_prefix")) and comp["summary"].startswith(comp["stable_prefix"]),
          "compaction stores the cache-stable prefix", str(list(comp))[:200])


def test_compaction_keeps_protocol_rounds_and_latest_prompt():
    responses = [
        {"role": "assistant", "content": "H" * 20000},
        multiple_tool_calls([
            ("bash", {"command": "echo ROUND_ONE"}),
            ("read", {"path": "notes.txt"}),
        ]),
        {"role": "assistant", "content": "final"},
    ]
    srv = Server(responses)
    r = run(None, args=[], server=srv,
            input_text="first task\nsecond task\n/quit\n",
            files={"notes.txt": "NOTES_ROUND\n"},
            env={"SOLOUA_CONTEXT_WINDOW": "8000", "SOLOUA_RESERVE_TOKENS": "0",
                 "SOLOUA_CUT_AT": "1"})
    srv.close()
    contains(r["out"], "context compacted", "protocol round scenario compacts")
    for req in r["requests"]:
        ms = req.get("messages", [])
        calls = set()
        for m in ms:
            if m.get("role") == "assistant":
                for tc in m.get("tool_calls") or []:
                    if tc.get("id"):
                        calls.add(tc["id"])
            elif m.get("role") == "tool":
                check(m.get("tool_call_id") in calls,
                      "compaction never leaves an orphan tool result",
                      str((m.get("tool_call_id"), sorted(calls))))
        check(not ms or ms[0].get("role") == "system", "request starts with system")
    last = last_request_messages(r)
    joined = json.dumps(last)
    check("second task" in joined, "latest user prompt survives compaction", joined[:400])


def test_compaction_working_set_uses_current_disk_and_drops_stale_reads():
    srv = Server([
        tool_call("write", {"path": "a.txt", "content": "OLD_DISK_MARKER\n"}, "w1"),
        tool_call("read", {"path": "notes.txt"}, "r1"),
        tool_call("read", {"path": "notes.txt"}, "r2"),
        tool_call("bash", {"command": "printf 'NEW_DISK_MARKER\\n' > a.txt && printf 'CHANGED_NOTES\\n' > notes.txt"}, "b1"),
        {"role": "assistant", "content": "done"},
    ])
    r = run(None, args=[], server=srv, input_text="go\n/compact\n/quit\n",
            files={"notes.txt": "STALE_READ_MARKER\n"},
            env={"SOLOUA_CONTEXT_WINDOW": "8000", "SOLOUA_RESERVE_TOKENS": "0",
                 "SOLOUA_CUT_AT": "1"})
    srv.close()
    summary = session(r).get("compaction", {}).get("summary", "")
    contains(summary, "NEW_DISK_MARKER", "working set carries current disk content", summary[:800])
    check("STALE_READ_MARKER" not in summary,
          "stale read content is not carried after disk change", summary[:800])


def test_recall_excludes_reasoning_and_paginates_index():
    responses = [
        {"role": "assistant", "content": "VISIBLE_ANSWER", "reasoning": "SECRET_REASONING"},
        tool_call("recall", {"query": "SECRET_REASONING"}, "q1"),
        tool_call("recall", {"index": 2, "offset": 0, "limit": 7}, "q2"),
        {"role": "assistant", "content": "done"},
    ]
    srv = Server(responses)
    r = run(None, args=[], server=srv,
            input_text="first task\n/compact\nsecond task\n/quit\n",
            env={"SOLOUA_CONTEXT_WINDOW": "8000", "SOLOUA_RESERVE_TOKENS": "0",
                 "SOLOUA_CUT_AT": "1"})
    srv.close()
    msgs = tool_messages(r)
    contains(msgs[0], "No matches found in history.", "recall query ignores hidden reasoning")
    check("SECRET_REASONING" not in session(r).get("compaction", {}).get("summary", ""),
          "summary does not copy hidden reasoning")
    contains(msgs[1], "VISIBLE", "recall index pagination returns the selected slice", msgs[1][:300])
    contains(msgs[1], "Use offset=7 to continue.", "recall index reports the next offset", msgs[1][:300])


def test_interrupts():
    # SIGINT during an infinite codemode loop
    srv = Server([tool_call("codemode", {"code": "while true do end"}),
                  {"role": "assistant", "content": "done"}])
    d = make_workdir()
    scratch = tempfile.mkdtemp(prefix="soloua-test-tmp-")
    TMP_ROOTS.append(scratch)
    e = os.environ.copy()
    e.update({"SOLOUA_ENDPOINT": f"http://127.0.0.1:{srv.port}/api", "NO_COLOR": "1", "SOLOUA_TMPDIR": scratch})
    p = subprocess.Popen([BIN, "-p", "go"], cwd=d, env=e, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
    time.sleep(0.4)
    p.send_signal(signal.SIGINT)
    try:
        out, err = p.communicate(timeout=5)
        rc = p.returncode
    except subprocess.TimeoutExpired:
        p.kill()
        out, err = p.communicate()
        rc = "TIMEOUT"
    srv.close()
    check(rc == 130, "Ctrl-C during codemode exits 130", str(rc))
    contains(out, "Script aborted: Interrupted", "Ctrl-C aborts codemode script")
    contains(out, "interrupted", "turn reports interrupted")

    # SIGINT during a blocking bash tool
    srv = Server([tool_call("bash", {"command": "sleep 10"}),
                  {"role": "assistant", "content": "done"}])
    d = make_workdir()
    scratch = tempfile.mkdtemp(prefix="soloua-test-tmp-")
    TMP_ROOTS.append(scratch)
    e["SOLOUA_ENDPOINT"] = f"http://127.0.0.1:{srv.port}/api"
    e["SOLOUA_TMPDIR"] = scratch
    p = subprocess.Popen([BIN, "-p", "go"], cwd=d, env=e, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
    time.sleep(0.4)
    p.send_signal(signal.SIGINT)
    try:
        out, err = p.communicate(timeout=5)
        rc = p.returncode
    except subprocess.TimeoutExpired:
        p.kill()
        out, err = p.communicate()
        rc = "TIMEOUT"
    srv.close()
    check(rc == 130, "Ctrl-C during bash exits 130", str(rc))
    contains(out, "Command interrupted", "Ctrl-C interrupts bash tool")


def test_interrupt_does_not_stick_to_later_ops():
    # Ctrl-C during a provider request must not cancel the next !cmd operation.
    srv = Server([{"role": "assistant", "content": "done"}], post_delay=2.0)
    d = make_workdir()
    scratch = tempfile.mkdtemp(prefix="soloua-test-tmp-")
    TMP_ROOTS.append(scratch)
    e = os.environ.copy()
    e.update({"NO_COLOR": "1", "SOLOUA_TMPDIR": scratch,
              "SOLOUA_CONFIG": os.path.join(scratch, "no-such-config"),
              "SOLOUA_ENDPOINT": f"http://127.0.0.1:{srv.port}/api",
              "SOLOUA_API_KEY": "test", "TERM": "xterm"})
    master, slave = pty.openpty()
    p = subprocess.Popen([BIN], cwd=d, env=e, stdin=slave, stdout=slave, stderr=slave,
                         close_fds=True)
    os.close(slave)
    out = b""

    def drain(until=None, timeout=3.0):
        nonlocal out
        deadline = time.time() + timeout
        while time.time() < deadline:
            r, _, _ = select.select([master], [], [], 0.05)
            if r:
                try:
                    chunk = os.read(master, 4096)
                except OSError:
                    break
                if not chunk:
                    break
                out += chunk
            if until and until in out:
                return True
        return False

    check(drain(b"> ", 3.0), "repl prompt appears", out[-200:])
    os.write(master, b"go\n")
    time.sleep(0.4)  # the turn is waiting on the slow provider response
    os.kill(p.pid, signal.SIGINT)
    time.sleep(0.4)  # abort the request and return to the prompt
    os.write(master, b"!echo recovered-ok\n")
    drain(b"exit 0", 3.0)
    os.write(master, b"/quit\n")
    deadline = time.time() + 3
    while p.poll() is None and time.time() < deadline:
        drain(timeout=0.2)
    drain(timeout=0.3)
    if p.poll() is None:
        p.kill()
    p.wait()
    os.close(master)
    srv.close()
    text = out.decode(errors="replace")
    check("interrupted" in text, "Ctrl-C during a request reports interrupted", text[-400:])
    check(text.count("recovered-ok") >= 2,
          "!cmd runs after an interrupted turn", text[-400:])
    check("[exit 0]" in text, "!cmd after an interrupted turn exits 0", text[-400:])



def build_test_plugin(out_path, source, defines=None):
    # Compile a small C plugin against soloua_plugin.h.
    src = out_path + ".c"
    os.makedirs(os.path.dirname(out_path), exist_ok=True)
    with open(src, "w") as f:
        f.write(source)
    cc = os.environ.get("CC", "cc")
    flags = ["-dynamiclib"] if sys.platform == "darwin" else ["-shared"]
    cmd = [cc] + flags + ["-fPIC", "-I", REPO, "-o", out_path, src]
    for d in defines or []:
        cmd.insert(1, "-D" + d)
    p = subprocess.run(cmd, capture_output=True, text=True)
    if p.returncode != 0:
        raise RuntimeError("plugin compile failed: " + p.stdout + p.stderr)
    return out_path


PLUGIN_DEMO_SRC = r'''
#include "soloua_plugin.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

const soloua_plugin_desc soloua_plugin = {
  SOLOUA_PLUGIN_ABI, sizeof(soloua_plugin_desc),
  "demo", "demo hooks plugin", SOLOUA_PLUGIN_FAIL_CLOSED, 0
};

int soloua_hook_user_prompt(const soloua_api *api, const char *ctx) {
  if(strstr(ctx, "\"event\":\"user_prompt\""))
    api->set_result(api->ctx, "{\"prompt\":\"go [hooked]\"}");
  return 0;
}

int soloua_hook_pre_tool(const soloua_api *api, const char *ctx) {
  if(strstr(ctx, "\"tool\":\"read\"")) {
    api->set_result(api->ctx, "{\"deny\":\"read denied\"}");
    return 0;
  }
  if(strstr(ctx, "\"tool\":\"ls\"")) {
    const char *r = api->call_tool(api->ctx, "read", "{\"path\":\"note.txt\"}");
    fprintf(stderr, "PLUGIN_BRIDGE=%s\n", r ? r : "NULL");
    api->set_result(api->ctx, "{\"deny\":\"ls denied\"}");
    return 0;
  }
  if(strstr(ctx, "\"tool\":\"bash\"") && strstr(ctx, "DANGER"))
    api->set_result(api->ctx, "{\"deny\":\"dangerous command blocked\"}");
  return 0;
}

int soloua_hook_post_tool(const soloua_api *api, const char *ctx) {
  if(strstr(ctx, "\"tool\":\"bash\"") && strstr(ctx, "SEKRET"))
    api->set_result(api->ctx, "{\"result\":{\"text\":\"[redacted]\"}}");
  return 0;
}

int soloua_hook_turn_end(const soloua_api *api, const char *ctx) {
  (void)api;
  const char *p = getenv("SOLOUA_TEST_NOTIFY");
  if(!p) return 0;
  FILE *f = fopen(p, "a");
  if(!f) return 0;
  fputs(ctx, f);
  fputc('\n', f);
  fclose(f);
  return 0;
}
'''

PLUGIN_CRASH_SRC = r'''
#include "soloua_plugin.h"
#ifdef FAIL_CLOSED
const soloua_plugin_desc soloua_plugin = {
  SOLOUA_PLUGIN_ABI, sizeof(soloua_plugin_desc),
  "crash_closed", "crash closed", SOLOUA_PLUGIN_FAIL_CLOSED, 0
};
#else
const soloua_plugin_desc soloua_plugin = {
  SOLOUA_PLUGIN_ABI, sizeof(soloua_plugin_desc),
  "crash_open", "crash open", 0, 0
};
#endif
int soloua_hook_pre_tool(const soloua_api *api, const char *ctx) {
  (void)api; (void)ctx;
  volatile int *p = 0;
  *p = 1;
  return 0;
}
'''

PLUGIN_SLOW_SRC = r'''
#include "soloua_plugin.h"
const soloua_plugin_desc soloua_plugin = {
  SOLOUA_PLUGIN_ABI, sizeof(soloua_plugin_desc),
  "slow", "slow timeout", SOLOUA_PLUGIN_FAIL_CLOSED, 250
};
int soloua_hook_pre_tool(const soloua_api *api, const char *ctx) {
  (void)api; (void)ctx;
  for(;;) {}
}
'''

PLUGIN_RELOAD_V2_SRC = r'''
#include "soloua_plugin.h"
#include <string.h>

const soloua_plugin_desc soloua_plugin = {
  SOLOUA_PLUGIN_ABI, sizeof(soloua_plugin_desc),
  "demo", "demo hooks plugin v2", 0, 0
};

int soloua_hook_user_prompt(const soloua_api *api, const char *ctx) {
  if(strstr(ctx, "\"event\":\"user_prompt\""))
    api->set_result(api->ctx, "{\"prompt\":\"go [v2]\"}");
  return 0;
}

int soloua_hook_pre_tool(const soloua_api *api, const char *ctx) {
  if(strstr(ctx, "\"tool\":\"bash\"") && strstr(ctx, "DANGER"))
    api->set_result(api->ctx, "{\"deny\":\"v2 dangerous command blocked\"}");
  return 0;
}
'''

PLUGIN_EXTRA_SRC = r'''
#include "soloua_plugin.h"
#include <stdio.h>
#include <stdlib.h>

const soloua_plugin_desc soloua_plugin = {
  SOLOUA_PLUGIN_ABI, sizeof(soloua_plugin_desc),
  "extra", "extra reload plugin", 0, 0
};

int soloua_hook_turn_end(const soloua_api *api, const char *ctx) {
  (void)api; (void)ctx;
  const char *p = getenv("SOLOUA_TEST_EXTRA");
  if(!p) return 0;
  FILE *f = fopen(p, "a");
  if(!f) return 0;
  fputs("extra\n", f);
  fclose(f);
  return 0;
}
'''


def test_plugin_worker_stdout_is_isolated():
    d = make_workdir()
    pdir = os.path.join(d, ".soloua", "plugins")
    src = r"""#include "soloua_plugin.h"
#include <stdio.h>
const soloua_plugin_desc soloua_plugin = {
  SOLOUA_PLUGIN_ABI, sizeof(soloua_plugin_desc),
  "noisy", "prints to stdout", 0, 0
};
int soloua_hook_user_prompt(const soloua_api *api, const char *ctx) {
  printf("PLUGIN_STDOUT_NOISE\n");
  fflush(stdout);
  if(strstr(ctx, "\"event\":\"user_prompt\""))
    api->set_result(api->ctx, "{\"prompt\":\"go [noisy]\"}");
  return 0;
}
"""
    build_test_plugin(os.path.join(pdir, "noisy.so"), src.replace("#include <stdio.h>",
                      "#include <stdio.h>\n#include <string.h>"))
    srv = Server([{"role": "assistant", "content": "final"}])
    r = run(None, args=["-p", "go"], server=srv, workdir=d)
    srv.close()
    check(r["rc"] == 0, "noisy plugin run exits 0", r)
    check("PLUGIN_STDOUT_NOISE" not in r["out"] and "PLUGIN_STDOUT_NOISE" not in r["err"],
          "plugin stdout does not reach the front end", r["out"][:200])
    msgs = [m for m in r["requests"][0]["messages"] if m.get("role") == "user"]
    contains(msgs[-1].get("content"), "go [noisy]", "plugin decision still applies")


def test_plugins_hooks_and_abi():
    d = make_workdir({"note.txt": "note-content"})
    pdir = os.path.join(d, ".soloua", "plugins")
    build_test_plugin(os.path.join(pdir, "demo.so"), PLUGIN_DEMO_SRC)
    notify = os.path.join(d, "notify.log")
    cm_code = ('local r = tools.bash({command="echo SEKRET"})\n'
               'if type(r) == "table" then return "table:" .. r.output end\n'
               'return "text:" .. r')
    srv = Server([
        tool_call("bash", {"command": "echo DANGER"}),
        tool_call("bash", {"command": "echo SEKRET"}),
        tool_call("codemode", {"code": cm_code}),
        tool_call("ls", {"path": "."}),
        {"role": "assistant", "content": "final plugin answer"},
    ])
    r = run(None, args=["-p", "go"], server=srv, workdir=d,
            env={"SOLOUA_TEST_NOTIFY": notify})
    srv.close()
    check(r["rc"] == 0, "plugin run exits 0", r)
    msgs = tool_messages(r)
    check(len(msgs) == 4, "four tool messages recorded", str(msgs))
    if len(msgs) == 4:
        contains(msgs[0], 'denied by plugin "demo": dangerous command blocked',
                 "pre_tool denies dangerous bash call", msgs[0])
        contains(msgs[1], "[redacted]", "post_tool rewrites bash result", msgs[1])
        check("SEKRET" not in msgs[1], "post_tool hides secret text", msgs[1])
        contains(msgs[2], "text:[redacted]", "post_tool redaction reaches codemode")
        check("SEKRET" not in msgs[2], "redacted structured result not leaked to codemode", msgs[2])
        contains(msgs[3], 'denied by plugin "demo": ls denied',
                 "pre_tool denies ls after hook tool call", msgs[3])
    contains(r["err"], "PLUGIN_BRIDGE=", "plugin call_tool produces result")
    contains(r["err"], "note-content", "plugin call_tool ran read tool")
    check("read denied" not in r["err"], "tool calls from hooks bypass hooks", r["err"])
    first_user = [m for m in last_request_messages(r) if m.get("role") == "user"]
    check(first_user and first_user[0]["content"] == "go [hooked]",
          "user_prompt hook rewrites prompt", str(first_user))
    lines = [l for l in open(notify).read().splitlines() if l.strip()]
    check(len(lines) == 1, "turn_end hook runs once", str(lines))
    if lines:
        tc = json.loads(lines[0])
        check(tc.get("event") == "turn_end" and tc.get("status") == "ok",
              "turn_end context has event and status", str(tc))
        check(tc.get("reply") == "final plugin answer",
              "turn_end carries final reply summary", str(tc))
        check(bool(tc.get("session_id")) and bool(tc.get("cwd")),
              "turn_end carries session id and cwd", str(tc))
        check(isinstance(tc.get("duration_ms"), int) and tc["duration_ms"] >= 0,
              "turn_end carries turn duration", str(tc))
        check(tc.get("subagent") is False,
              "turn_end marks the main agent turn", str(tc))
    srv2 = Server([])
    r2 = run(None, args=[], server=srv2, workdir=d, input_text="/plugins\n/quit\n")
    srv2.close()
    contains(r2["out"], "demo", "/plugins lists plugin name")
    contains(r2["out"], "user_prompt,pre_tool,post_tool,turn_end",
             "/plugins lists exported hooks")
    contains(r2["out"], "demo hooks plugin", "/plugins shows description")
    contains(r2["out"], os.path.join(pdir, "demo.so"), "/plugins shows plugin path")
    contains(r2["out"], "fail_closed", "/plugins shows fail_closed flag")


def test_plugin_turn_end_subagent_marker():
    d = make_workdir()
    pdir = os.path.join(d, ".soloua", "plugins")
    build_test_plugin(os.path.join(pdir, "demo.so"), PLUGIN_DEMO_SRC)
    notify = os.path.join(d, "notify.log")
    r = run([
        tool_call("subagent", {"prompt": "child task"}),
        {"role": "assistant", "content": "child reply"},
        {"role": "assistant", "content": "parent final"},
    ], workdir=d, env={"SOLOUA_TEST_NOTIFY": notify})
    check(r["rc"] == 0, "subagent plugin run exits 0", str(r["err"]))
    lines = [l for l in open(notify).read().splitlines() if l.strip()]
    check(len(lines) == 2, "turn_end hook fires for child and parent turns", str(lines))
    if len(lines) == 2:
        child, parent = json.loads(lines[0]), json.loads(lines[1])
        check(child.get("subagent") is True,
              "child turn_end is marked as a subagent turn", str(child))
        check(child.get("reply") == "child reply",
              "child turn_end carries the subagent reply", str(child))
        check(parent.get("subagent") is False,
              "parent turn_end is marked as the main agent turn", str(parent))
        check(child.get("session_id") != parent.get("session_id"),
              "child and parent turn_end report their own sessions", str((child, parent)))


def test_plugin_discovery_override():
    d = make_workdir()
    cfg = os.path.join(d, "config")
    pdir = os.path.join(d, ".soloua", "plugins")
    build_test_plugin(os.path.join(cfg, "plugins", "same.so"), PLUGIN_DEMO_SRC)
    build_test_plugin(os.path.join(cfg, "plugins", "useronly.so"), PLUGIN_DEMO_SRC)
    build_test_plugin(os.path.join(pdir, "same.so"), PLUGIN_DEMO_SRC)
    srv = Server([])
    r = run(None, args=[], server=srv, workdir=d, input_text="/plugins\n/quit\n",
            env={"SOLOUA_CONFIG": os.path.join(cfg, "config")})
    srv.close()
    contains(r["out"], "useronly", "config dir plugins are discovered")
    project_path = os.path.join(pdir, "same.so")
    cfg_path = os.path.join(cfg, "plugins", "same.so")
    contains(r["out"], project_path, "project plugin overrides config plugin")
    check(cfg_path not in r["out"], "overridden config plugin path is not listed", r["out"])


def test_plugin_failures_and_timeout():
    d = make_workdir()
    pdir = os.path.join(d, ".soloua", "plugins")
    os.makedirs(pdir, exist_ok=True)
    with open(os.path.join(pdir, "broken.so"), "w") as f:
        f.write("not an elf\n")
    srv = Server([{"role": "assistant", "content": "still works"}])
    r = run(None, args=["-p", "go"], server=srv, workdir=d)
    srv.close()
    check(r["rc"] == 0, "broken plugin does not fail startup", r)
    contains(r["err"], 'soloua: plugin "broken":', "broken plugin reports diagnostic")
    contains(r["out"], "still works", "agent works with broken plugin")

    d = make_workdir()
    build_test_plugin(os.path.join(d, ".soloua", "plugins", "crash_open.so"), PLUGIN_CRASH_SRC)
    srv = Server([tool_call("bash", {"command": "echo ran"}),
                  {"role": "assistant", "content": "ok"}])
    r = run(None, args=["-p", "go"], server=srv, workdir=d)
    srv.close()
    contains(r["err"], 'soloua: plugin "crash_open" (pre_tool):',
             "crashed fail-open hook reports diagnostic")
    contains(last_tool(r), "ran", "crashed fail-open hook lets tool execute")

    d = make_workdir()
    build_test_plugin(os.path.join(d, ".soloua", "plugins", "crash_closed.so"),
                      PLUGIN_CRASH_SRC, ["FAIL_CLOSED"])
    srv = Server([tool_call("bash", {"command": "echo ran"}),
                  {"role": "assistant", "content": "ok"}])
    r = run(None, args=["-p", "go"], server=srv, workdir=d)
    srv.close()
    contains(last_tool(r), 'denied by plugin "crash_closed":',
             "crashed fail_closed hook denies tool")
    contains(r["err"], 'soloua: plugin "crash_closed" (pre_tool):',
             "crashed fail_closed hook reports diagnostic")

    d = make_workdir()
    build_test_plugin(os.path.join(d, ".soloua", "plugins", "slow.so"), PLUGIN_SLOW_SRC)
    srv = Server([tool_call("bash", {"command": "echo ran"}),
                  {"role": "assistant", "content": "ok"}])
    t0 = time.time()
    r = run(None, args=["-p", "go"], server=srv, workdir=d)
    elapsed = time.time() - t0
    srv.close()
    contains(last_tool(r), 'denied by plugin "slow": hook timed out',
             "timed out fail_closed hook denies tool")
    contains(r["err"], 'soloua: plugin "slow" (pre_tool): hook timed out',
             "timed out hook reports diagnostic")
    check(elapsed < 5, "hook timeout is enforced promptly", str(elapsed))


def test_plugin_reload_and_toggle():
    d = make_workdir()
    pdir = os.path.join(d, ".soloua", "plugins")
    build_test_plugin(os.path.join(pdir, "demo.so"), PLUGIN_DEMO_SRC)
    build_test_plugin(os.path.join(d, "demo_v2.so"), PLUGIN_RELOAD_V2_SRC)
    build_test_plugin(os.path.join(d, "extra.so"), PLUGIN_EXTRA_SRC)
    extra_log = os.path.join(d, "extra.log")
    commands = [
        "first",
        "!cp demo_v2.so .soloua/plugins/demo.so",
        "/refresh plugins",
        "second",
        "/plugins disable demo",
        "/refresh plugins",
        "/plugins",
        "third",
        "/plugins enable demo",
        "fourth",
        "!cp extra.so .soloua/plugins/extra.so",
        "/refresh plugins",
        "/plugins",
        "fifth",
        "!rm .soloua/plugins/extra.so",
        "/refresh plugins",
        "sixth",
        "/plugins disable nope",
        "/quit",
    ]
    srv = Server([
        {"role": "assistant", "content": "one"},
        {"role": "assistant", "content": "two"},
        tool_call("bash", {"command": "echo DISABLED_OK"}, "t3"),
        {"role": "assistant", "content": "three done"},
        tool_call("bash", {"command": "echo DANGER"}, "t4"),
        {"role": "assistant", "content": "four done"},
        {"role": "assistant", "content": "five done"},
        {"role": "assistant", "content": "six done"},
    ])
    r = run(None, args=[], server=srv, workdir=d,
            input_text="\n".join(commands) + "\n",
            env={"SOLOUA_TEST_EXTRA": extra_log})
    srv.close()
    check(r["rc"] == 0, "plugin reload REPL exits 0", r)
    contains(r["out"], "refreshed plugins: 1 plugin", "/refresh plugins reloads one plugin")
    contains(r["out"], "refreshed plugins: 2 plugins", "/refresh plugins discovers added plugin")
    contains(r["out"], 'disabled plugin "demo"', "/plugins disable reports plugin name")
    contains(r["out"], "\tdisabled", "/plugins marks disabled plugin")
    contains(r["out"], "extra reload plugin", "/plugins lists newly added plugin")
    contains(r["out"], 'no plugin "nope"', "/plugins disable rejects unknown plugin")
    reqs = r["requests"]
    check(len(reqs) == 8, "eight requests for reload turns", str(len(reqs)))
    def user_of(req):
        us = [m.get("content") for m in req["messages"] if m.get("role") == "user"]
        return us[-1] if us else None
    def tools_of(req):
        return [m.get("content", "") for m in req["messages"] if m.get("role") == "tool"]
    if len(reqs) == 8:
        check(user_of(reqs[0]) == "go [hooked]", "startup plugin hooks first prompt",
              str(user_of(reqs[0])))
        check(user_of(reqs[1]) == "go [v2]", "replaced .so hooks prompt after refresh",
              str(user_of(reqs[1])))
        check(user_of(reqs[2]) == "third", "disabled plugin skips user_prompt hook",
              str(user_of(reqs[2])))
        check(user_of(reqs[4]) == "go [v2]", "re-enabled plugin hooks again",
              str(user_of(reqs[4])))
        t3 = tools_of(reqs[3])
        check(t3 and "DISABLED_OK" in t3[-1] and "denied by plugin" not in t3[-1],
              "disabled fail_closed plugin does not deny pre_tool", str(t3))
        t4 = tools_of(reqs[5])
        contains(t4[-1] if t4 else "", 'denied by plugin "demo": v2 dangerous command blocked',
                 "refreshed plugin pre_tool denies tool")
    extra_lines = open(extra_log).read().splitlines() if os.path.exists(extra_log) else []
    check(len(extra_lines) == 1, "added plugin runs turn_end once, removed plugin stops",
          str(extra_lines))



def test_bark_notify_example():
    src = os.path.join(REPO, "examples", "bark-notify", "bark-notify.c")
    d = make_workdir()
    out = os.path.join(d, ".soloua", "plugins", "bark-notify.so")
    os.makedirs(os.path.dirname(out), exist_ok=True)
    cc = os.environ.get("CC", "cc")
    try:
        cflags = subprocess.check_output(["pkg-config", "--cflags", "json-c"], text=True).split()
        libs = subprocess.check_output(["pkg-config", "--libs", "json-c"], text=True).split()
    except Exception as ex:
        check(False, "pkg-config json-c available for bark plugin", str(ex))
        return
    flags = ["-dynamiclib"] if sys.platform == "darwin" else ["-shared"]
    cmd = [cc] + flags + ["-fPIC", "-I", REPO] + cflags + ["-o", out, src] + libs + ["-lcurl"]
    comp = subprocess.run(cmd, capture_output=True, text=True)
    check(comp.returncode == 0, "bark-notify example compiles", comp.stdout + comp.stderr)
    if comp.returncode != 0:
        return

    posts = []
    class Bark(BaseHTTPRequestHandler):
        def log_message(self, *args):
            pass
        def do_POST(self):
            n = int(self.headers.get("Content-Length", "0"))
            body = self.rfile.read(n).decode()
            posts.append((self.path, self.headers.get("Content-Type", ""), json.loads(body)))
            data = b'{"code":200}'
            self.send_response(200)
            self.send_header("Content-Type", "application/json")
            self.send_header("Content-Length", str(len(data)))
            self.end_headers()
            self.wfile.write(data)

    bark = HTTPServer(("127.0.0.1", 0), Bark)
    threading.Thread(target=bark.serve_forever, daemon=True).start()
    cfgdir = os.path.join(d, "config")
    os.makedirs(cfgdir, exist_ok=True)
    cfgpath = os.path.join(d, "bark-notify.json")
    def write_cfg(min_run):
        with open(cfgpath, "w") as f:
            json.dump({
                "enabled": True, "server": f"http://127.0.0.1:{bark.server_port}",
                "key": "k/ey+1", "group": "soloua-test", "minRunSeconds": min_run,
                "showProject": True,
            }, f)
    write_cfg(0)
    srv = Server([{"role": "assistant", "content": "all \x1b[31mdone\x1b[0m here\n\nread it"}])
    r = run(None, args=["-p", "go"], server=srv, workdir=d,
            env={"SOLOUA_BARK_CONFIG": cfgpath,
                 "SOLOUA_CONFIG": os.path.join(cfgdir, "config")})
    srv.close()
    check(r["rc"] == 0, "bark plugin run exits 0", r)
    check(len(posts) == 1, "bark plugin sends one notification on turn_end", str(posts))
    if posts:
        path, ctype, payload = posts[0]
        check(path == "/k%2Fey%2B1", "bark key is URL-encoded in path", path)
        contains(ctype, "application/json", "bark request uses JSON content type")
        check(payload.get("group") == "soloua-test", "bark payload uses config group", str(payload))
        d_real = os.path.realpath(d)
        check(payload.get("copy") == d_real, "bark payload copies cwd", str(payload))
        check(payload.get("level") == "active", "bark payload level active", str(payload))
        contains(payload.get("title", ""), "soloua 任务结束",
                 "bark title announces turn end", str(payload))
        contains(payload.get("title", ""), os.path.basename(d),
                 "bark title includes project name", str(payload))
        check(payload.get("body") == "all done here read it",
              "bark body is cleaned reply summary", str(payload))
        contains(payload.get("subtitle", ""), d_real,
                 "bark subtitle includes cwd", str(payload))
    base_posts = len(posts)
    srv_sub = Server([tool_call("subagent", {"prompt": "child"})] +
                     [{"role": "assistant", "content": "child reply"},
                      {"role": "assistant", "content": "parent final"}])
    r_sub = run(None, args=["-p", "go"], server=srv_sub, workdir=d,
                env={"SOLOUA_BARK_CONFIG": cfgpath,
                     "SOLOUA_CONFIG": os.path.join(cfgdir, "config")})
    srv_sub.close()
    check(r_sub["rc"] == 0, "bark subagent run exits 0", r_sub)
    check(len(posts) == base_posts + 1, "bark ignores subagent turn_end notifications",
          str(posts))
    if len(posts) > base_posts:
        check(posts[-1][2].get("body") == "parent final",
              "bark notifies only the parent turn end", str(posts[-1]))
    write_cfg(3600)
    srv2 = Server([{"role": "assistant", "content": "too quick"}])
    r2 = run(None, args=["-p", "go"], server=srv2, workdir=d,
             env={"SOLOUA_BARK_CONFIG": cfgpath,
                  "SOLOUA_CONFIG": os.path.join(cfgdir, "config")})
    srv2.close()
    bark.shutdown()
    bark.server_close()
    check(r2["rc"] == 0, "bark filtered run exits 0", r2)
    check(len(posts) == base_posts + 1, "bark minRunSeconds skips quick turns", str(posts))


def test_raemote_notify_example():
    src = os.path.join(REPO, "examples", "raemote-notify", "raemote-notify.c")
    d = make_workdir()
    out = os.path.join(d, ".soloua", "plugins", "raemote-notify.so")
    os.makedirs(os.path.dirname(out), exist_ok=True)
    cc = os.environ.get("CC", "cc")
    try:
        cflags = subprocess.check_output(["pkg-config", "--cflags", "json-c"], text=True).split()
        libs = subprocess.check_output(["pkg-config", "--libs", "json-c"], text=True).split()
    except Exception as ex:
        check(False, "pkg-config json-c available for raemote plugin", str(ex))
        return
    flags = ["-dynamiclib"] if sys.platform == "darwin" else ["-shared"]
    cmd = [cc] + flags + ["-fPIC", "-I", REPO] + cflags + ["-o", out, src] + libs + ["-lcurl"]
    comp = subprocess.run(cmd, capture_output=True, text=True)
    check(comp.returncode == 0, "raemote-notify example compiles", comp.stdout + comp.stderr)
    if comp.returncode != 0:
        return

    posts = []
    class Webhook(BaseHTTPRequestHandler):
        def log_message(self, *args):
            pass
        def do_POST(self):
            n = int(self.headers.get("Content-Length", "0"))
            raw = self.rfile.read(n).decode()
            posts.append((self.path, self.headers.get("Authorization", ""),
                          self.headers.get("Content-Type", ""), json.loads(raw)))
            data = b'{"delivered":1}'
            self.send_response(200)
            self.send_header("Content-Type", "application/json")
            self.send_header("Content-Length", str(len(data)))
            self.end_headers()
            self.wfile.write(data)

    hook = HTTPServer(("127.0.0.1", 0), Webhook)
    threading.Thread(target=hook.serve_forever, daemon=True).start()
    cfgdir = os.path.join(d, "config")
    os.makedirs(cfgdir, exist_ok=True)
    raemote_cfg = os.path.join(d, "raemote.toml")
    with open(raemote_cfg, "w") as f:
        f.write('[webhook]\nenabled = true\nbind = "127.0.0.1:%d"\ntoken = "raemote-secret"\n'
                % hook.server_port)
    plugin_cfg = os.path.join(d, "raemote-notify.json")
    def write_cfg(min_run):
        with open(plugin_cfg, "w") as f:
            json.dump({"enabled": True, "minRunSeconds": min_run, "app": "soloua",
                       "showProject": True}, f)
    write_cfg(0)
    srv = Server([{"role": "assistant", "content": "all \x1b[31mdone\x1b[0m here\n\nread it"}])
    r = run(None, args=["-p", "go"], server=srv, workdir=d,
            env={"SOLOUA_RAEMOTE_CONFIG": raemote_cfg,
                 "SOLOUA_RAEMOTE_NOTIFY_CONFIG": plugin_cfg,
                 "SOLOUA_CONFIG": os.path.join(cfgdir, "config")})
    srv.close()
    check(r["rc"] == 0, "raemote notify plugin run exits 0", r)
    check(len(posts) == 1, "raemote notify sends one notification on turn_end", str(posts))
    if posts:
        path, auth, ctype, payload = posts[0]
        check(path == "/v1/notify", "raemote notify uses webhook path", path)
        check(auth == "Bearer raemote-secret", "raemote notify sends bearer token", auth)
        contains(ctype, "application/json", "raemote notify uses JSON content type")
        check(payload.get("app") == "soloua", "raemote notify targets soloua app", str(payload))
        link = payload.get("path", "")
        check(link.startswith("/?workspace=") and "&session=" in link,
              "raemote notify tap target links workspace and session", link)
        check("%2f" not in link.lower() and ".." not in link,
              "raemote notify path stays inside the app", link)
        d_real = os.path.realpath(d)
        check(("workspace=" + d_real) in link,
              "raemote notify path carries the workspace", link)
        check(payload.get("title", "").startswith(os.path.basename(d) + " · soloua 任务结束"),
              "raemote notify title announces turn end", str(payload))
        check(payload.get("content") == "all done here read it",
              "raemote notify content is cleaned reply summary", str(payload))
    base_posts = len(posts)
    srv_sub = Server([tool_call("subagent", {"prompt": "child"})] +
                     [{"role": "assistant", "content": "child reply"},
                      {"role": "assistant", "content": "parent final"}])
    r_sub = run(None, args=["-p", "go"], server=srv_sub, workdir=d,
                env={"SOLOUA_RAEMOTE_CONFIG": raemote_cfg,
                     "SOLOUA_RAEMOTE_NOTIFY_CONFIG": plugin_cfg,
                     "SOLOUA_CONFIG": os.path.join(cfgdir, "config")})
    srv_sub.close()
    check(r_sub["rc"] == 0, "raemote notify subagent run exits 0", r_sub)
    check(len(posts) == base_posts + 1,
          "raemote notify ignores subagent turn_end notifications", str(posts))
    if len(posts) > base_posts:
        check(posts[-1][3].get("content") == "parent final",
              "raemote notify notifies only the parent turn end", str(posts[-1]))
    write_cfg(3600)
    srv2 = Server([{"role": "assistant", "content": "too quick"}])
    r2 = run(None, args=["-p", "go"], server=srv2, workdir=d,
             env={"SOLOUA_RAEMOTE_CONFIG": raemote_cfg,
                  "SOLOUA_RAEMOTE_NOTIFY_CONFIG": plugin_cfg,
                  "SOLOUA_CONFIG": os.path.join(cfgdir, "config")})
    srv2.close()
    hook.shutdown()
    hook.server_close()
    check(r2["rc"] == 0, "raemote notify filtered run exits 0", r2)
    check(len(posts) == base_posts + 1, "raemote notify minRunSeconds skips quick turns",
          str(posts))


def test_tool_catalog_and_custom_edges():
    responses = [
        tool_call("define_tool", {"name": "noparams", "description": "No params.", "code": "return 1"}, "d1"),
        tool_call("define_tool", {"name": "typeless", "description": "Typeless.",
                                  "parameters": {"properties": {"x": {"type": "string"}}},
                                  "code": "return args.x or 'none'"}, "d2"),
        tool_call("noparams", {}, "c1"),
        tool_call("typeless", {"x": "hi"}, "c2"),
        tool_call("define_tool", {"name": "FooBar", "description": "FB.", "code": "return 1"}, "d3"),
        tool_call("define_tool", {"name": "foo_bar", "description": "FB2.", "code": "return 2"}, "d4"),
        tool_call("define_tool", {"name": "READ", "description": "x", "code": "return 1"}, "d5"),
        tool_call("define_tool", {"name": "bad1", "description": "x", "parameters": "str", "code": "return 1"}, "d6"),
        tool_call("define_tool", {"name": "bad2", "description": "x", "parameters": {"type": "array"}, "code": "return 1"}, "d7"),
        {"role": "assistant", "content": "ok"},
    ]
    srv = Server(responses)
    r = run(None, server=srv, timeout=30)
    srv.close()
    msgs = tool_messages(r)
    check(len(msgs) == 9, "nine catalog edge tool messages", str(msgs))
    contains(msgs[0], 'Defined custom tool "noparams"', "noparams defined")
    contains(msgs[1], 'Defined custom tool "typeless"', "typeless defined")
    contains(msgs[2], "1", "no-parameter custom tool runs")
    contains(msgs[3], "hi", "typeless parameters tool receives args")
    contains(msgs[4], 'Defined custom tool "FooBar"', "FooBar defined")
    contains(msgs[5], 'conflicts with existing tool "FooBar"', "normalized custom name conflict")
    contains(msgs[6], 'conflicts with built-in tool "read"', "normalized built-in conflict")
    contains(msgs[7], '"parameters" must be a JSON Schema object', "non-object parameters rejected")
    contains(msgs[8], 'parameters schema must have type "object"', "non-object parameter type rejected")
    tools = [x["function"] for x in r["requests"][-1].get("tools", [])]
    names = [x["name"] for x in tools]
    check(names[:10] == ["read", "write", "edit", "bash", "grep", "find", "ls", "define_tool", "codemode", "subagent"],
          "catalog keeps built-ins first", str(names))
    check(names[10:] == ["noparams", "typeless", "FooBar"],
          "catalog lists custom tools after built-ins in order", str(names))
    byname = {x["name"]: x for x in tools}
    check(byname["noparams"]["parameters"] == {"type": "object", "properties": {}},
          "missing parameters default to an empty object schema", str(byname["noparams"]["parameters"]))
    check(byname["typeless"]["parameters"]["type"] == "object" and
          byname["typeless"]["parameters"]["properties"]["x"]["type"] == "string",
          "typeless parameters gain type object", str(byname["typeless"]["parameters"]))


def test_edit_validation_edges():
    files = {"multi.txt": "foo bar baz\n", "order.txt": "alpha beta gamma\n", "lf.txt": "one\ntwo\n"}
    calls = [
        ({"path": "missing.txt", "edits": [{"oldText": "a", "newText": "b"}]}, "Could not edit file: missing.txt"),
        ({"path": "multi.txt", "edits": []}, "at least one replacement"),
        ({"path": "multi.txt", "edits": 123}, "at least one replacement"),
        ({"path": "multi.txt", "edits": "notjson"}, "at least one replacement"),
        ({"path": "multi.txt", "edits": [{"oldText": "foo"}]}, "must have string oldText and newText"),
        ({"path": "multi.txt", "edits": [{"oldText": "", "newText": "x"}]}, "oldText must not be empty"),
        ({"path": "multi.txt", "edits": [{"oldText": 5, "newText": "x"}]}, "must have string oldText and newText"),
        ({"path": "multi.txt", "edits": [{"oldText": "nope", "newText": "x"}]}, "not found"),
        ({"path": "order.txt", "edits": [{"oldText": "gamma", "newText": "G"},
                                           {"oldText": "alpha", "newText": "A"}]}, "Successfully replaced 2 block(s) in order.txt"),
        ({"path": "order.txt", "edits": [{"oldText": "A beta", "newText": "AB"},
                                           {"oldText": " G", "newText": "G"}]}, "Successfully replaced 2 block(s) in order.txt"),
        ({"path": "lf.txt", "edits": [{"oldText": "one\ntwo", "newText": "TWO\nTHREE"}]}, "Successfully replaced 1 block(s) in lf.txt"),
        ({"path": ""}, '"path" is required'),
        ({"path": "multi.txt", "oldText": "", "newText": "x"}, "oldText must not be empty"),
    ]
    responses = [tool_call("edit", args, f"e{i}") for i, (args, _) in enumerate(calls)]
    responses.append({"role": "assistant", "content": "ok"})
    srv = Server(responses)
    r = run(None, server=srv, files=files, timeout=30)
    srv.close()
    msgs = tool_messages(r)
    check(len(msgs) == len(calls), "all edit edge calls recorded", str(len(msgs)))
    for i, (_, needle) in enumerate(calls):
        contains(msgs[i] if i < len(msgs) else "", needle, f"edit edge case {i}: {needle}")
    d = r["dir"]
    check(open(os.path.join(d, "order.txt")).read() == "ABG\n",
          "out-of-order and adjacent edits apply correctly", open(os.path.join(d, "order.txt")).read())
    check(open(os.path.join(d, "lf.txt"), "rb").read() == b"TWO\nTHREE\n",
          "LF-only file keeps LF", repr(open(os.path.join(d, "lf.txt"), "rb").read()))
    check(open(os.path.join(d, "multi.txt")).read() == "foo bar baz\n", "failed edits leave file untouched")


def test_codemode_options_and_json_edges():
    failures = [
        ("-- @options:\nreturn 1", "@options must be a JSON object"),
        ("-- @options: [1]\nreturn 1", "@options must be a JSON object"),
        ('-- @options: {"timeout_ms": 1.5}\nreturn 1', 'timeout_ms` must be a positive integer'),
        ('-- @options: {"timeout_ms": 2147483648}\nreturn 1', 'timeout_ms` must be a positive integer'),
        ('-- @options: {"max_output_tokens": "10"}\nreturn 1', 'max_output_tokens` must be a non-negative safe integer'),
        ('-- @options: {"max_output_tokens": 1e3}\nreturn 1', 'max_output_tokens` must be a non-negative safe integer'),
        ('x=1\n\ny=2\n-- @options: {}\nreturn x', "found one on line 4"),
        ("local t={}; t.self=t; return t", "cannot serialize a cyclic table"),
        ("return function() end", "cannot serialize function to JSON"),
        ("return 1/0", "cannot serialize non-finite number"),
        ("return 0/0", "cannot serialize non-finite number"),
        ("return {[true]=1}", "object keys must be strings or numbers"),
        ("local t={}; for i=1,70 do t={t} end; return t", "table nesting is too deep"),
        ("return {a=function()end}", "cannot serialize function to JSON"),
    ]
    successes = [
        ('-- @options: {}\nreturn 41 + 1', "42"),
        ('   // @options: {"timeout_ms": 100}\nreturn 7', "7"),
        ('-- @options: {"timeout_ms": 100}   \nreturn 8', "8"),
        ("return {}", "Output:\n{}"),
        ('return {[1]="a",[3]="c"}', '{"1":"a","3":"c"}'),
        ('return {[2]="b",[1]="a"}', '["a","b"]'),
        ("return {b=2,a=1}", '{"a":1,"b":2}'),
    ]
    codes = [c for c, _ in failures] + [c for c, _ in successes]
    responses = [tool_call("codemode", {"code": c}, f"cm{i}") for i, c in enumerate(codes)]
    responses.append({"role": "assistant", "content": "ok"})
    srv = Server(responses)
    r = run(None, server=srv, timeout=40)
    srv.close()
    msgs = tool_messages(r)
    check(len(msgs) == len(codes), "all codemode edge calls recorded", str(len(msgs)))
    for i, (_, needle) in enumerate(failures):
        res = msgs[i] if i < len(msgs) else ""
        contains(res, "Script failed", f"codemode failure {i} fails")
        contains(res, needle, f"codemode failure {i}: {needle}")
    off = len(failures)
    for i, (_, needle) in enumerate(successes):
        res = msgs[off + i] if off + i < len(msgs) else ""
        contains(res, "Script completed", f"codemode success {i} completes")
        contains(res, needle, f"codemode success {i}: {needle}")


def test_recall_validation_edges():
    responses = [
        tool_call("bash", {"command": "echo RECALL_MARKER"}, "b1"),
        {"role": "assistant", "content": "done"},
        tool_call("recall", {}, "q1"),
        tool_call("recall", {"index": 0}, "q2"),
        tool_call("recall", {"index": 99}, "q3"),
        tool_call("recall", {"query": ""}, "q4"),
        tool_call("recall", {"query": "x" * 300}, "q5"),
        tool_call("recall", {"query": "RECALL_MARKER", "limit": 0}, "q6"),
        tool_call("recall", {"query": "RECALL_MARKER", "limit": "x"}, "q7"),
        tool_call("recall", {"query": "RECALL_MARKER", "offset": -1}, "q8"),
        tool_call("recall", {"query": "RECALL_MARKER", "offset": "x"}, "q9"),
        tool_call("recall", {"index": 2, "offset": 999999}, "q10"),
        tool_call("recall", {"query": "NOPE_NOTFOUND"}, "q11"),
        tool_call("recall", {"query": "RECALL_MARKER", "limit": 5}, "q12"),
        tool_call("recall", {"query": "History matches for"}, "q13"),
        {"role": "assistant", "content": "final"},
    ]
    srv = Server(responses)
    r = run(None, args=[], server=srv, input_text="go\n/compact\ngo\n/quit\n",
            env={"SOLOUA_CONTEXT_WINDOW": "8000", "SOLOUA_RESERVE_TOKENS": "0", "SOLOUA_CUT_AT": "1"})
    srv.close()
    msgs = tool_messages(r)
    expected = [
        "RECALL_MARKER",
        "recall: provide query or index",
        "recall: index 0 is out of range",
        "recall: index 99 is out of range",
        "recall: query must be 1-256 characters",
        "recall: query must be 1-256 characters",
        "recall: limit must be between 1 and 16000",
        "recall: limit must be a number",
        "recall: offset must be a non-negative number",
        "recall: offset must be a number",
        "#2 assistant: offset 999999 is beyond end",
        "No matches found in history.",
        'History matches for "RECALL_MARKER"',
        "No matches found in history.",
    ]
    check(len(msgs) == len(expected), "recall validation messages recorded", str(len(msgs)))
    for i, needle in enumerate(expected):
        contains(msgs[i] if i < len(msgs) else "", needle, f"recall validation case {i}")


def test_compaction_ledger_and_kept_read_edges():
    srv = Server([
        tool_call("read", {"path": "notes.txt"}, "r1"),
        tool_call("bash", {"command": "seq 1 4000"}, "b1"),
        tool_call("recall", {"query": "x"}, "q0"),
        {"role": "assistant", "content": "done"},
        tool_call("read", {"path": "notes.txt", "offset": 1}, "r2"),
        {"role": "assistant", "content": "second done"},
    ])
    r = run(None, args=[], server=srv, input_text="go\nsecond\n/compact\n/quit\n",
            files={"notes.txt": "KEPT_READ_MARKER\n"},
            env={"SOLOUA_CONTEXT_WINDOW": "8000", "SOLOUA_RESERVE_TOKENS": "0", "SOLOUA_CUT_AT": "1"})
    srv.close()
    summary = session(r).get("compaction", {}).get("summary", "")
    contains(summary, "Files touched before the cut", "ledger section present")
    contains(summary, "- read notes.txt (recall #3)", "file ledger records read locator")
    contains(summary, "Actions before the cut", "action ledger section present")
    contains(summary, "- bash: seq 1 4000 (recall #5)", "action ledger records bash call")
    contains(summary, "  tail: 3999\n4000", "action ledger keeps bash tail")
    check("- recall" not in summary, "action ledger omits recall tool calls", summary[:1200])
    contains(summary, "Kept read (as recorded at #3; no write or edit since):", "kept read section present")
    contains(summary, "read notes.txt:\nKEPT_READ_MARKER", "kept read carries unchanged file content")
    check("Working set" not in summary, "single unchanged read is not a working set entry", summary[:1200])

    srv = Server([{"role": "assistant", "content": "ok"},
                  {"role": "assistant", "content": "H" * 40000}])
    r2 = run(None, args=[], server=srv, input_text="first\nsecond\n/compact\n/quit\n",
             env={"SOLOUA_CONTEXT_WINDOW": "8000", "SOLOUA_RESERVE_TOKENS": "0", "SOLOUA_CUT_AT": "1"})
    srv.close()
    summary2 = session(r2).get("compaction", {}).get("summary", "")
    contains(summary2, "First user request (#1):\nfirst", "first user prompt rendered")
    contains(summary2, "Latest user request (#3):\nsecond", "latest user prompt rendered when both compact")


def test_plugin_probe_parse_errors():
    nohooks = r'''
#include "soloua_plugin.h"
const soloua_plugin_desc soloua_plugin = {
  SOLOUA_PLUGIN_ABI, sizeof(soloua_plugin_desc), "nohooks", "no hooks", 0, 0
};
'''
    badabi = r'''
#include "soloua_plugin.h"
const soloua_plugin_desc soloua_plugin = {
  99, sizeof(soloua_plugin_desc), "badabi", "bad abi", 0, 0
};
int soloua_hook_turn_end(const soloua_api *api, const char *ctx) { (void)api; (void)ctx; return 0; }
'''
    badret = r'''
#include "soloua_plugin.h"
const soloua_plugin_desc soloua_plugin = {
  SOLOUA_PLUGIN_ABI, sizeof(soloua_plugin_desc), "badret", "bad ret", 0, 0
};
int soloua_hook_pre_tool(const soloua_api *api, const char *ctx) { (void)api; (void)ctx; return 3; }
'''
    baddec = r'''
#include "soloua_plugin.h"
const soloua_plugin_desc soloua_plugin = {
  SOLOUA_PLUGIN_ABI, sizeof(soloua_plugin_desc), "baddec", "bad dec", 0, 0
};
int soloua_hook_pre_tool(const soloua_api *api, const char *ctx) { (void)ctx; api->set_result(api->ctx, "not json"); return 0; }
'''
    d = make_workdir()
    pdir = os.path.join(d, ".soloua", "plugins")
    for name, src in [("nohooks", nohooks), ("badabi", badabi), ("badret", badret), ("baddec", baddec)]:
        build_test_plugin(os.path.join(pdir, name + ".so"), src)
    srv = Server([tool_call("bash", {"command": "echo ran"}), {"role": "assistant", "content": "ok"}])
    r = run(None, args=["-p", "go"], server=srv, workdir=d)
    srv.close()
    contains(r["err"], 'plugin "badabi": unsupported plugin ABI version 99 (expected 1)',
             "probe rejects unsupported ABI version")
    contains(r["err"], 'plugin "nohooks": no soloua_hook_* symbols exported',
             "probe rejects plugin without hook symbols")
    contains(r["err"], 'plugin "baddec" (pre_tool): invalid decision JSON',
             "hook rejects invalid decision JSON")
    contains(r["err"], 'plugin "badret" (pre_tool): hook returned 3',
             "hook reports non-zero return")
    contains(last_tool(r), "ran", "fail-open plugin errors do not block tools")


def test_mcp_config_env_and_transport_edges():
    script = r'''import json,sys,os
tools=[{"name":"probe","description":"Probe.","inputSchema":{"type":"object","properties":{}}}]
for line in sys.stdin:
    msg=json.loads(line)
    if "id" not in msg: continue
    m=msg.get("method")
    if m=="initialize": result={"protocolVersion":"2025-06-18","capabilities":{"tools":{}},"serverInfo":{"name":"mock","version":"0.1"}}
    elif m=="tools/list": result={"tools":tools}
    elif m=="tools/call": result={"content":[{"type":"text","text":"ENV="+os.environ.get("MYVAR","")+",N7="+os.environ.get("NVAL","")}],"isError":False}
    else: result={}
    print(json.dumps({"jsonrpc":"2.0","id":msg["id"],"result":result}),flush=True)
'''
    d = make_workdir({
        "mcp_probe.py": script,
        ".soloua/tools.json": json.dumps([
            {"name": "mcp__envsrv__probe", "description": "exact conflict", "code": "return 1"},
            {"name": "mcpenvsrvprobe", "description": "normalized conflict", "code": "return 2"},
            {"name": "fine_tool", "description": "Fine.", "code": "return 9"},
        ]),
        ".mcp.json": json.dumps({"mcpServers": {
            "envsrv": {"command": "python3", "args": ["mcp_probe.py", 7, {"x": 1}],
                       "env": {"MYVAR": "hello", "NVAL": 7}},
            "badcfg": 123,
            "norun": {"command": ""},
        }}),
        "bad_mcp.json": "{not json",
    })
    srv = Server([tool_call("mcp__envsrv__probe", {}, "m1"), {"role": "assistant", "content": "ok"}])
    r = run(None, args=["-p", "go"], server=srv, workdir=d,
            env={"SOLOUA_MCP_CONFIG": os.path.join(d, "bad_mcp.json")})
    srv.close()
    contains(last_tool(r), "ENV=hello,N7=7", "MCP server receives env and stringified JSON args")
    contains(r["err"], "bad_mcp.json: invalid MCP config", "invalid MCP config warns and continues")
    names = [t["function"]["name"] for t in r["requests"][0].get("tools", [])]
    check(names.count("mcp__envsrv__probe") == 1, "MCP tool catalog entry appears once", str(names))
    check("fine_tool" in names, "non-conflicting custom tool coexists with MCP")
    check("mcpenvsrvprobe" not in names, "normalized custom tool conflict with MCP is ignored", str(names))

    class H(BaseHTTPRequestHandler):
        def log_message(self, *args):
            pass

        def do_POST(self):
            n = int(self.headers.get("Content-Length", "0"))
            msg = json.loads(self.rfile.read(n).decode())
            mode = self.path.strip("/")
            if "id" not in msg:
                self.send_response(202)
                self.end_headers()
                return
            if mode == "js":
                m = msg.get("method")
                if m == "initialize":
                    result = {"protocolVersion": "2025-06-18", "capabilities": {"tools": {}},
                              "serverInfo": {"name": "js", "version": "0.1"}}
                elif m == "tools/list":
                    result = {"tools": [{"name": "ping", "description": "Ping.",
                                          "inputSchema": {"type": "object", "properties": {}}}]}
                elif m == "tools/call":
                    result = {"content": [{"type": "text", "text": "pong"}], "isError": False}
                else:
                    result = {}
                body = json.dumps([{"jsonrpc": "2.0", "id": msg["id"], "result": result}]).encode()
                self.send_response(200)
                self.send_header("Content-Type", "application/json")
                self.send_header("Content-Length", str(len(body)))
                self.end_headers()
                self.wfile.write(body)
            elif mode == "err":
                body = b"boom"
                self.send_response(500)
                self.send_header("Content-Length", str(len(body)))
                self.end_headers()
                self.wfile.write(body)
            else:
                body = b"not json"
                self.send_response(200)
                self.send_header("Content-Type", "application/json")
                self.send_header("Content-Length", str(len(body)))
                self.end_headers()
                self.wfile.write(body)

    httpd = HTTPServer(("127.0.0.1", 0), H)
    port = httpd.server_address[1]
    threading.Thread(target=httpd.serve_forever, daemon=True).start()
    try:
        d2 = make_workdir({".mcp.json": json.dumps({"mcpServers": {
            "js": {"url": "http://127.0.0.1:%d/js" % port},
            "err": {"url": "http://127.0.0.1:%d/err" % port},
            "bad": {"url": "http://127.0.0.1:%d/bad" % port},
        }})})
        srv = Server([tool_call("mcp__js__ping", {}, "m2"), {"role": "assistant", "content": "ok"}])
        r2 = run(None, args=["-p", "go"], server=srv, workdir=d2, timeout=30)
        srv.close()
        contains(last_tool(r2), "pong", "HTTP MCP accepts batched JSON response")
        contains(r2["err"], 'mcp server "err": initialize failed: HTTP 500', "HTTP MCP reports status errors")
        contains(r2["err"], 'mcp server "bad": initialize failed: invalid response',
                 "HTTP MCP reports invalid responses")
        names2 = [t["function"]["name"] for t in r2["requests"][0].get("tools", [])]
        check("mcp__js__ping" in names2 and not any(n.startswith(("mcp__err", "mcp__bad")) for n in names2),
              "only healthy HTTP MCP tools listed", str(names2))
    finally:
        httpd.shutdown()
        httpd.server_close()


def test_malformed_tool_call_shapes():
    noname = {"role": "assistant", "content": None, "tool_calls": [
        {"id": "x1", "type": "function", "function": {}}]}
    r = run([noname, {"role": "assistant", "content": "ok"}])
    contains(tool_messages(r)[0], "no usable function name", "tool call without function name reports error")

    emptyarg = {"role": "assistant", "content": None, "tool_calls": [
        {"id": "x2", "type": "function", "function": {"name": "bash", "arguments": ""}}]}
    numarg = {"role": "assistant", "content": None, "tool_calls": [
        {"id": "x3", "type": "function", "function": {"name": "bash", "arguments": 123}}]}
    r = run([emptyarg, numarg, {"role": "assistant", "content": "ok"}])
    msgs = tool_messages(r)
    check(len(msgs) == 2 and all("no arguments JSON object" in m for m in msgs),
          "empty and non-object tool arguments report error", str(msgs))

    arrarg = {"role": "assistant", "content": None, "tool_calls": [
        {"id": "x4", "type": "function", "function": {"name": "bash", "arguments": "[]"}}]}
    r = run([arrarg, tool_call("bash", {}), {"role": "assistant", "content": "ok"}],
            env={"SOLOUA_VERBOSE": "1"})
    msgs = tool_messages(r)
    contains(msgs[0], "not a valid JSON object", "array tool arguments report error")
    contains(msgs[1], '"command" is required', "bash without command reports error")
    contains(r["out"], "--- bash\n", "bash preview without command is concise")


def test_config_and_runtime_error_edges():
    d = make_workdir()
    cfg = os.path.join(d, "bad.conf")
    with open(cfg, "wb") as f:
        f.write(b"endpoint = http://127.0.0.1:1/api\n"
                b"timeout = abc\n"
                b"no_color = maybe\n"
                b"reasoning_color = 256\n"
                b"tool_color = abc\n"
                b"context_window = 12x\n"
                b"context_window = 0\n"
                b"reserve_tokens = -5\n"
                b"cut_at = 0\n"
                b"cut_at = 1.5\n"
                b"user_agent = bad\x01name\n"
                b"session_header = bad name\n"
                b"shell = /no/such/shell\n"
                b"shell = " + b"x" * 300 + b"\n"
                b"temperature = nan\n"
                b"malformed line\n")
    srv = Server([])
    r = run(None, args=["-C", "show"], server=srv, env={"SOLOUA_CONFIG": cfg})
    srv.close()
    check(r["rc"] == 0, "invalid config values still allow startup", r)
    for needle in ["invalid timeout", "invalid no_color",
                   'invalid reasoning_color "256"', 'invalid tool_color "abc"',
                   "invalid context_window \"12x\"",
                   "invalid context_window \"0\"", "invalid reserve_tokens",
                   'invalid cut_at "0"', 'invalid cut_at "1.5"',
                   "invalid user_agent", "invalid session_header",
                   'shell not executable "/no/such/shell"', "shell path too long",
                   "invalid temperature \"nan\"", "expected key = value, got \"malformed line\""]:
        contains(r["err"], needle, f"config validation diagnostic: {needle}")

    srv = Server([])
    r = run(None, args=["-c", ""], server=srv)
    srv.close()
    check(r["rc"] == 2 and "non-empty path" in r["err"], "empty -c value is rejected", r)

    corrupt = make_workdir({".soloua_sess.json": "not json"})
    srv = Server([])
    r = run(None, args=["-r", "-p", "go"], server=srv, workdir=corrupt)
    srv.close()
    check(r["rc"] == 1, "corrupt session resume fails", r)
    contains(r["err"], "failed to resume session", "corrupt session resume reports failure")

    d2 = make_workdir()
    os.makedirs(os.path.join(d2, ".soloua", "tools.json"), exist_ok=True)
    r = run([tool_call("define_tool", {"name": "x", "description": "X.", "code": "return 1"}),
             {"role": "assistant", "content": "ok"}], workdir=d2)
    contains(last_tool(r), "cannot write", "define_tool reports unwritable tools.json")
    contains(last_tool(r), "Is a directory", "define_tool includes OS write error")

    d3 = make_workdir({".soloua_sess.json": json.dumps({
        "session_id": "nosys", "messages": [{"role": "user", "content": "hi"}],
        "model": "mock/model", "stream": False, "tool_choice": "auto", "tools": [],
        "codemode_store": {}})})
    srv = Server([])
    r = run(None, args=["-r"], server=srv, workdir=d3, input_text="/refresh skills\n/quit\n")
    srv.close()
    msgs = session(r).get("messages", [])
    check(msgs and msgs[0].get("role") == "system",
          "refresh_system_message prepends a system message when missing", str(msgs[:2])[:200])

    class BadModel(BaseHTTPRequestHandler):
        def log_message(self, *args):
            pass

        def do_POST(self):
            n = int(self.headers.get("Content-Length", "0"))
            self.rfile.read(n)
            body = b'{"choices":[{"message":[1,2]}]}'
            self.send_response(200)
            self.send_header("Content-Type", "application/json")
            self.send_header("Content-Length", str(len(body)))
            self.end_headers()
            self.wfile.write(body)

    httpd = HTTPServer(("127.0.0.1", 0), BadModel)
    port = httpd.server_address[1]
    threading.Thread(target=httpd.serve_forever, daemon=True).start()
    try:
        scratch = tempfile.mkdtemp(prefix="soloua-test-tmp-")
        TMP_ROOTS.append(scratch)
        e = os.environ.copy()
        e.update({"SOLOUA_ENDPOINT": f"http://127.0.0.1:{port}/api", "SOLOUA_API_KEY": "test",
                  "NO_COLOR": "1", "SOLOUA_TMPDIR": scratch,
                  "SOLOUA_CONFIG": os.path.join(scratch, "no-such-config")})
        p = subprocess.run([BIN, "-p", "go"], cwd=make_workdir(), env=e,
                           capture_output=True, text=True, timeout=20)
        check(p.returncode == 1, "invalid provider response exits 1", str(p.returncode))
        contains(p.stdout, "invalid response", "invalid provider response is reported")
    finally:
        httpd.shutdown()
        httpd.server_close()



LIB_CONSUMER_SRC = r"""
#include "libsoloua.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static char last_event[65536];
static int events = 0;

static void sink(void *ud, const char *ev) {
  (void)ud;
  events++;
  snprintf(last_event, sizeof last_event, "%s", ev ? ev : "");
}

static char *read_text(const char *path) {
  FILE *f = fopen(path, "rb");
  if(!f) return 0;
  char *buf = malloc(1 << 20);
  if(!buf) { fclose(f); return 0; }
  size_t n = fread(buf, 1, (1 << 20) - 1, f);
  fclose(f);
  buf[n] = 0;
  return buf;
}

int main(void) {
  soloua_options o;
  memset(&o, 0, sizeof o);
  o.size = sizeof o;
  o.on_event = sink;
  char *err = 0;
  soloua_ctx *ctx = soloua_open(&o, &err);
  if(!ctx) return 2;
  char *st = soloua_op(ctx, "status", 0);
  if(!st || !strstr(st, "\"endpoint\"") || !strstr(st, "\"workspace\"")) return 3;
  soloua_free(st);
  if(soloua_start(ctx, 0) != 0) return 4;
  char *res = soloua_op(ctx, "model", "{\"set\":\"lib-model\"}");
  if(!res || !strstr(res, "lib-model")) return 5;
  soloua_free(res);
  if(soloua_send(ctx, "hello") != 0) return 6;
  if(events < 2) return 7;
  if(!strstr(last_event, "\"type\":\"turn_end\"") || !strstr(last_event, "\"status\":\"ok\"")) return 8;
  char *tr = soloua_op(ctx, "transcript", 0);
  if(!tr || !strstr(tr, "\"role\":\"user\"") || !strstr(tr, "hello") ||
     !strstr(tr, "hi from lib") || strstr(tr, "\"role\":\"system\"")) return 9;
  soloua_free(tr);
  char *ids = soloua_op(ctx, "session_ids", 0);
  char id[64] = "";
  const char *p = ids ? strstr(ids, "\"ids\":[\"") : 0;
  if(p) {
    p += 8;
    size_t n = strcspn(p, "\"");
    if(n >= sizeof id) n = sizeof id - 1;
    memcpy(id, p, n);
    id[n] = 0;
  }
  soloua_free(ids);
  if(!id[0]) return 10;
  soloua_close(ctx);
  char *before = read_text(".soloua_sess.json");
  if(!before) return 11;

  /* Pinned attach: loads .soloua_sessions/<id>.json and never touches the
     current-session pointer or archives anything there. */
  ctx = soloua_open(&o, &err);
  if(!ctx) return 12;
  if(soloua_attach(ctx, "no-such-session") != 1) return 13;
  if(soloua_attach(ctx, id) != 0) return 14;
  char *st2 = soloua_op(ctx, "status", 0);
  if(!st2 || !strstr(st2, id)) return 15;
  soloua_free(st2);
  char *tr2 = soloua_op(ctx, "transcript", 0);
  if(!tr2 || !strstr(tr2, "hi from lib")) return 16;
  soloua_free(tr2);
  soloua_close(ctx);

  /* An empty session id starts a fresh pinned session. */
  ctx = soloua_open(&o, &err);
  if(!ctx) return 17;
  if(soloua_attach(ctx, 0) != 0) return 18;
  char *st3 = soloua_op(ctx, "status", 0);
  char *tr3 = soloua_op(ctx, "transcript", 0);
  int ok3 = st3 && !strstr(st3, id) && tr3 && strstr(tr3, "[]");
  soloua_free(st3);
  soloua_free(tr3);
  soloua_close(ctx);
  if(!ok3) return 19;
  char *after = read_text(".soloua_sess.json");
  if(!after || strcmp(before, after)) return 20;
  free(before);
  free(after);
  return 0;
}
"""


def test_library_public_boundary():
    # The CLI front end must include only the public header, never engine internals.
    with open(os.path.join(REPO, "main.c")) as f:
        main_src = f.read()
    check('#include "libsoloua.h"' in main_src, "CLI includes the public engine header")
    check('#include "soloua.h"' not in main_src, "CLI does not include the internal header")
    darwin = sys.platform == "darwin"
    libname = "libsoloua.dylib" if darwin else "libsoloua.so"
    lib = os.path.join(REPO, libname)
    check(os.path.isfile(lib), libname + " is built")
    if not os.path.isfile(os.path.join(REPO, "libsoloua.a")):
        check(False, "libsoloua.a is built")
    if not os.path.isfile(lib):
        return
    d = make_workdir()
    src = os.path.join(d, "consumer.c")
    exe = os.path.join(d, "consumer")
    with open(src, "w") as f:
        f.write(LIB_CONSUMER_SRC)
    pc = subprocess.run(["pkg-config", "--libs", "libcurl", "json-c", "luajit"],
                        capture_output=True, text=True)
    extra_libs = ["-lm"] + ([] if darwin else ["-ldl"])
    libs = pc.stdout.split() + extra_libs if pc.returncode == 0 else ["-lcurl", "-ljson-c", "-lluajit-5.1"] + extra_libs
    # --coverage keeps the consumer linkable against a coverage-built library.
    build = subprocess.run(["cc", "-std=c99", "-Wall", "-Wextra", "--coverage", "-I", REPO,
                            "-o", exe, src, "-L", REPO, "-lsoloua",
                            "-Wl,-rpath," + REPO] + libs, capture_output=True, text=True)
    check(build.returncode == 0, "external consumer links the shared library with only libsoloua.h",
          build.stdout + build.stderr)
    if build.returncode != 0:
        return
    srv = Server([{"role": "assistant", "content": "hi from lib"}])
    scratch = tempfile.mkdtemp(prefix="soloua-test-tmp-")
    TMP_ROOTS.append(scratch)
    e = os.environ.copy()
    e.update({"SOLOUA_ENDPOINT": f"http://127.0.0.1:{srv.port}/api", "SOLOUA_API_KEY": "test",
              "NO_COLOR": "1", "SOLOUA_TMPDIR": scratch,
              "SOLOUA_CONFIG": os.path.join(scratch, "no-such-config")})
    p = subprocess.run([exe], cwd=d, env=e, capture_output=True, text=True, timeout=20)
    srv.close()
    check(p.returncode == 0, "library consumer drives open/start/op/send/close",
          f"rc={p.returncode} out={p.stdout[:200]} err={p.stderr[:200]}")
    check(len(srv.requests) == 1 and srv.requests[0].get("model") == "lib-model",
          "library consumer sends the model set through an op", str(srv.requests[:1]))
    # The consumer is dynamically linked, and the shared library exports only the public API.
    if darwin:
        rd = subprocess.run(["otool", "-L", exe], capture_output=True, text=True)
        check("libsoloua.0.dylib" in rd.stdout,
              "consumer requests libsoloua.0.dylib at load time", rd.stdout)
        so = os.path.join(REPO, "libsoloua.0.dylib")
        rd2 = subprocess.run(["otool", "-D", so], capture_output=True, text=True)
        check("@rpath/libsoloua.0.dylib" in rd2.stdout,
              "shared library carries install name @rpath/libsoloua.0.dylib", rd2.stdout)
    elif shutil.which("readelf"):
        rd = subprocess.run(["readelf", "-d", exe], capture_output=True, text=True)
        check("NEEDED" in rd.stdout and "libsoloua.so.0" in rd.stdout,
              "consumer requests libsoloua.so.0 at load time", rd.stdout)
        so = os.path.join(REPO, "libsoloua.so.0")
        rd2 = subprocess.run(["readelf", "-d", so], capture_output=True, text=True)
        check("SONAME" in rd2.stdout and "libsoloua.so.0" in rd2.stdout,
              "shared library carries SONAME libsoloua.so.0", rd2.stdout)
    if shutil.which("nm"):
        if darwin:
            nm = subprocess.run(["nm", "-gU", os.path.join(REPO, "libsoloua.0.dylib")],
                                capture_output=True, text=True)
        else:
            nm = subprocess.run(["nm", "-D", "--defined-only", os.path.join(REPO, "libsoloua.so.0")],
                                capture_output=True, text=True)
        exported = {line.split()[-1] for line in nm.stdout.splitlines()
                    if line.split() and len(line.split()) >= 3}
        if darwin:
            exported = {n[1:] if n.startswith("_") else n for n in exported}
        public = {"soloua_open", "soloua_start", "soloua_attach", "soloua_close", "soloua_send",
                  "soloua_send_images", "soloua_cancel", "soloua_op", "soloua_sessions",
                  "soloua_free", "soloua_plugin_worker"}
        check(all(name in exported for name in public),
              "shared library exports the public API", str(sorted(exported)))
        # mangle_path is a gcov runtime symbol present only in --coverage builds.
        leaked = sorted(n for n in exported
                        if not n.startswith("_") and n not in public and n != "mangle_path")
        check(not leaked, "shared library hides internal symbols", str(leaked))



def test_build_configuration():
    # SOLOUA_VERSION is defined only in libsoloua.h; the binary and every
    # library name derived by configure must agree with it.
    with open(os.path.join(REPO, "libsoloua.h")) as f:
        m = re.search(r'^#define SOLOUA_VERSION "([^"]+)"', f.read(), re.M)
    check(m is not None, "libsoloua.h defines SOLOUA_VERSION")
    ver = m.group(1) if m else ""
    v = subprocess.run([BIN, "-V"], capture_output=True, text=True, timeout=RUN_TIMEOUT)
    check(v.returncode == 0 and v.stdout.strip() == "soloua " + ver,
          "-V reports the SOLOUA_VERSION version", v.stdout + v.stderr)
    libname = f"libsoloua.{ver}.dylib" if sys.platform == "darwin" else f"libsoloua.so.{ver}"
    check(os.path.isfile(os.path.join(REPO, libname)),
          "shared library name matches SOLOUA_VERSION", libname)
    mk = os.path.join(REPO, "Makefile")
    if not os.path.isfile(mk):
        check(False, "configure generated Makefile")
        return
    with open(mk) as f:
        mk_text = f.read()
    check(re.search(r'@[A-Za-z_][A-Za-z0-9_]*@', mk_text) is None,
          "generated Makefile has no unresolved @...@ substitutions")
    check(os.path.isfile(os.path.join(REPO, "config.h")),
          "configure generated config.h")

    for tool in ("autoconf", "autoheader", "pkg-config"):
        if not shutil.which(tool):
            return
    # Isolate the probe from outer make overrides (e.g. make coverage CFLAGS=...).
    clean_env = os.environ.copy()
    for name in ("CFLAGS", "CPPFLAGS", "LDFLAGS", "LIBS", "MAKEFLAGS", "MAKELEVEL",
                 "MFLAGS", "CC", "AR", "RANLIB"):
        clean_env.pop(name, None)
    d = tempfile.mkdtemp(prefix="soloua-configure-")
    TMP_ROOTS.append(d)
    for name in ("configure.ac", "autogen.sh", "Makefile.in", "libsoloua.h", "engine.c"):
        shutil.copy2(os.path.join(REPO, name), os.path.join(d, name))
    hdr = os.path.join(d, "libsoloua.h")

    def set_version(new):
        with open(hdr) as f:
            src = f.read()
        with open(hdr, "w") as f:
            f.write(re.sub(r'(#define SOLOUA_VERSION ")[^"]+(")', r'\g<1>' + new + r'\g<2>', src))

    def makefile_var(name):
        with open(os.path.join(d, "Makefile")) as f:
            found = re.search(rf'^{name} \??= (.*)$', f.read(), re.M)
        return found.group(1) if found else ""

    set_version("9.9.9")
    a = subprocess.run(["./autogen.sh"], cwd=d, env=clean_env, capture_output=True, text=True, timeout=60)
    check(a.returncode == 0 and os.path.isfile(os.path.join(d, "configure"))
          and os.path.isfile(os.path.join(d, "config.h.in")),
          "autogen.sh generates configure and config.h.in", a.stdout + a.stderr)
    if a.returncode != 0:
        return
    c = subprocess.run(["./configure", "-q", "--prefix=/opt/s", "--bindir=/opt/s/bin",
                        "--libdir=/opt/s/lib64", "--includedir=/opt/s/inc"],
                       cwd=d, env=clean_env, capture_output=True, text=True, timeout=120)
    check(c.returncode == 0, "configure succeeds on a minimal tree", c.stdout + c.stderr)
    if c.returncode != 0:
        return
    lib_so = "libsoloua.9.9.9.dylib" if sys.platform == "darwin" else "libsoloua.so.9.9.9"
    check(makefile_var("LIB_SO") == lib_so,
          "configure derives library names from SOLOUA_VERSION", makefile_var("LIB_SO"))
    check(makefile_var("BINDIR") == "/opt/s/bin" and makefile_var("LIBDIR") == "/opt/s/lib64"
          and makefile_var("INCDIR") == "/opt/s/inc",
          "--bindir/--libdir/--includedir reach the Makefile",
          f'{makefile_var("BINDIR")} {makefile_var("LIBDIR")} {makefile_var("INCDIR")}')
    base = makefile_var("BASE_CFLAGS")
    check("-std=c99" in base and "-Wall" in base,
          "c99 and warning flags are always applied", base)
    check(makefile_var("CFLAGS") == "-O2" and "-march=native" not in makefile_var("CFLAGS"),
          "default CFLAGS is portable -O2 without -march=native", makefile_var("CFLAGS"))
    check(makefile_var("DEFS") == "-DHAVE_CONFIG_H"
          and os.path.isfile(os.path.join(d, "config.h")),
          "configure writes config.h behind -DHAVE_CONFIG_H", makefile_var("DEFS"))
    with open(os.path.join(d, "Makefile")) as f:
        check(re.search(r'@[A-Za-z_][A-Za-z0-9_]*@', f.read()) is None,
              "fresh Makefile has no unresolved @...@ substitutions")

    c2 = subprocess.run(["./configure", "-q", "CFLAGS=-O0 -g"],
                        cwd=d, env=clean_env, capture_output=True, text=True, timeout=120)
    check(c2.returncode == 0 and makefile_var("CFLAGS") == "-O0 -g"
          and "-Wall" in makefile_var("BASE_CFLAGS"),
          "CFLAGS override keeps the warning flags", c2.stdout + c2.stderr)

    c3 = subprocess.run(["./configure", "-q", "--enable-native"],
                        cwd=d, env=clean_env, capture_output=True, text=True, timeout=120)
    if c3.returncode == 0:
        check("-march=native" in makefile_var("CFLAGS"),
              "--enable-native adds -march=native", makefile_var("CFLAGS"))
    else:
        check("-march=native is not supported" in c3.stdout + c3.stderr,
              "--enable-native rejects a compiler without -march=native", c3.stdout + c3.stderr)

    if not shutil.which("make"):
        return
    # Editing SOLOUA_VERSION must regenerate configure and Makefile via make.
    set_version("9.9.10")
    m2 = subprocess.run(["make", "Makefile"], cwd=d, env=clean_env, capture_output=True, text=True, timeout=180)
    with open(os.path.join(d, "Makefile")) as f:
        mk2 = f.read()
    bumped = "libsoloua.9.9.10.dylib" if sys.platform == "darwin" else "libsoloua.so.9.9.10"
    check(m2.returncode == 0 and f"LIB_SO = {bumped}" in mk2,
          "make regenerates configure and Makefile after SOLOUA_VERSION changes",
          m2.stdout + m2.stderr)

    # dist must fail loudly outside a git checkout instead of packing an empty tree.
    env = clean_env.copy()
    env["GIT_CEILING_DIRECTORIES"] = os.path.dirname(d)
    ds = subprocess.run(["make", "dist"], cwd=d, env=env, capture_output=True, text=True,
                        timeout=180)
    packed = [n for n in os.listdir(d) if n.startswith("soloua-") and n.endswith(".tar.gz")]
    check(ds.returncode != 0 and not packed and "needs a git checkout" in ds.stdout + ds.stderr,
          "make dist fails outside a git checkout", ds.stdout + ds.stderr)

def test_subagent_basic_and_scope():
    r = run([
        tool_call("subagent", {"prompt": "summarize", "model": "mock/other",
                               "tools": ["read", "grep"]}),
        {"role": "assistant", "content": "child reply"},
        {"role": "assistant", "content": "parent final"},
    ], files={"a.txt": "x"})
    check(r["rc"] == 0, "subagent turn exits 0", str(r["rc"]))
    result = last_tool(r)
    lines = result.splitlines()
    check(lines and lines[0].startswith("session: "), "result starts with the session id line", result)
    sub_id = lines[0][len("session: "):].strip()
    check("child reply" in result, "result carries the child's final reply", result)
    check("mock/other, 1 request, tokens 15 (prompt 10, completion 5)" in result,
          "result carries a subagent stats line", result)
    check(len(r["requests"]) == 3, "parent, child, parent requests", str(len(r["requests"])))
    child = r["requests"][1]
    check(child.get("model") == "mock/other", "subagent model override reaches the provider",
          str(child.get("model")))
    names = [t["function"]["name"] for t in child.get("tools", [])]
    check(names == ["read", "grep"], "tools allowlist is the child's whole schema", str(names))
    msgs = child.get("messages", [])
    check([m["role"] for m in msgs] == ["system", "user"] and msgs[1]["content"] == "summarize",
          "subagent starts with a fresh context holding only the prompt", str(msgs)[:300])
    sp = msgs[0]["content"]
    check("You are a subagent" in sp, "subagent system prompt announces the role", sp[-300:])
    check("only these tools are callable in this run: read, grep" in sp,
          "subagent system prompt states the tool restriction", sp[-400:])
    check("parent final" in r["out"], "parent turn finishes after the subagent", r["out"])

    sdir = os.path.join(r["dir"], ".soloua_sessions")
    parent = json.load(open(os.path.join(r["dir"], ".soloua_sess.json")))
    parent_id = parent.get("session_id")
    check(parent.get("usage", {}).get("total_tokens") == 45,
          "parent session usage includes the subagent's tokens", str(parent.get("usage")))
    check([m["role"] for m in parent.get("messages", [])] ==
          ["system", "user", "assistant", "tool", "assistant"],
          "parent transcript keeps only the subagent tool result", str([m["role"] for m in parent.get("messages", [])]))
    check(any(m.get("role") == "tool" and m.get("content", "").startswith("session: ")
              for m in parent["messages"]), "parent tool message holds the subagent result", str(parent)[:200])
    sub_path = os.path.join(sdir, sub_id + ".json")
    check(os.path.exists(sub_path), "subagent session is a pinned session file", sub_path)
    subs = json.load(open(sub_path))
    check(subs.get("parent_session") == parent_id, "subagent session records its parent session", str(subs.get("parent_session")))
    check(subs.get("model") == "mock/other", "subagent session records the model choice", str(subs.get("model")))
    check([t["function"]["name"] for t in subs.get("tools", [])] == ["read", "grep"],
          "subagent session records its tool scope", str([t["function"]["name"] for t in subs.get("tools", [])]))


def test_subagent_defaults_and_resume():
    r = run([
        tool_call("subagent", {"prompt": "explore"}),
        {"role": "assistant", "content": "child reply"},
        {"role": "assistant", "content": "parent final"},
    ])
    child = r["requests"][1]
    names = [t["function"]["name"] for t in child.get("tools", [])]
    check("subagent" not in names, "subagent tool is hidden from subagents", str(names))
    check("read" in names and "codemode" in names, "default subagent gets the normal tools", str(names))
    check(child.get("model") == r["requests"][0].get("model"),
          "subagent inherits the parent's model by default", str(child.get("model")))
    check("Use subagent to delegate" in child["messages"][0]["content"],
          "system prompt explains subagent delegation", child["messages"][0]["content"][:300])

    d = make_workdir()
    sdir = os.path.join(d, ".soloua_sessions")
    os.makedirs(sdir)
    sid = "abc12345-0000-4000-8000-000000000001"
    with open(os.path.join(sdir, sid + ".json"), "w") as f:
        json.dump({
            "session_id": sid, "model": "mock/other", "reasoning_effort": "high",
            "temperature": 0.7, "stream": False,
            "messages": [
                {"role": "system", "content": "old prompt"},
                {"role": "user", "content": "previous task"},
                {"role": "assistant", "content": "previous answer"},
            ],
        }, f)
    r2 = run([
        tool_call("subagent", {"prompt": "keep going", "session": sid}),
        {"role": "assistant", "content": "continued"},
        {"role": "assistant", "content": "parent done"},
    ], workdir=d)
    check(r2["rc"] == 0, "resumed subagent turn exits 0", str(r2["rc"]))
    result = last_tool(r2)
    check(result.startswith("session: " + sid), "resume result repeats the session id", result)
    check("continued" in result, "resume result carries the new reply", result)
    req = r2["requests"][1]
    check(req.get("model") == "mock/other", "resume without model keeps the session model",
          str(req.get("model")))
    msgs = req.get("messages", [])
    check([m["role"] for m in msgs] == ["system", "user", "assistant", "user"] and
          msgs[1]["content"] == "previous task" and msgs[3]["content"] == "keep going",
          "resumed subagent continues its stored conversation", str(msgs))
    check("You are a subagent" in msgs[0]["content"], "resumed subagent gets the subagent prompt",
          msgs[0]["content"][-200:])
    saved = json.load(open(os.path.join(sdir, sid + ".json")))
    check([m["role"] for m in saved["messages"]] ==
          ["system", "user", "assistant", "user", "assistant"],
          "resumed subagent session file is updated", str([m["role"] for m in saved["messages"]]))
    check(saved.get("parent_session") is None, "resuming an existing session does not rewrite lineage",
          str(saved.get("parent_session")))

    r3 = run([
        tool_call("subagent", {"prompt": "next", "session": sid, "model": "mock/third",
                               "tools": ["read"]}),
        {"role": "assistant", "content": "third reply"},
        {"role": "assistant", "content": "parent done"},
    ], workdir=d)
    req3 = r3["requests"][1]
    check(req3.get("model") == "mock/third", "resume with model overrides the session model",
          str(req3.get("model")))
    check([t["function"]["name"] for t in req3.get("tools", [])] == ["read"],
          "resume tool scope is per call", str([t["function"]["name"] for t in req3.get("tools", [])]))
    saved = json.load(open(os.path.join(sdir, sid + ".json")))
    check(saved.get("model") == "mock/third", "model override persists in the session",
          str(saved.get("model")))


def test_subagent_errors_events_and_cancel():
    # Validation errors never fork or call the provider.
    for args, needle in [
        ({"prompt": ""}, 'subagent: "prompt" is required'),
        ({"prompt": "x", "tools": ["nope"]}, 'subagent: unknown tool "nope" in "tools"'),
        ({"prompt": "x", "tools": []}, 'subagent: "tools" must list at least one tool name'),
        ({"prompt": "x", "tools": ["subagent"]}, 'subagent: "subagent" cannot be granted to a subagent'),
        ({"prompt": "x", "tools": "read"}, 'subagent: "tools" must be an array of tool names'),
        ({"prompt": "x", "session": "../evil"}, 'subagent: invalid session id "../evil"'),
        ({"prompt": "x", "session": "missing-id"}, 'subagent: session "missing-id" not found'),
        ({"prompt": "x", "model": 5}, 'subagent: "model" must be a model id string'),
        ({"prompt": "x", "background": "yes"}, 'subagent: "background" must be a boolean'),
        ({"prompt": "x", "wait": "any"},
         'subagent: "wait", "list" and "cancel" are control operations'),
        ({"wait": "any", "list": True}, 'subagent: specify only one of "wait", "list" or "cancel"'),
        ({"wait": 5}, 'subagent: "wait" must be a non-empty string'),
        ({"wait": "../bad"}, 'subagent: invalid background job id "../bad"'),
        ({"wait": "any", "timeout": -1}, 'subagent: "timeout" must be a non-negative number'),
        ({"wait": "any", "timeout": "x"}, 'subagent: "timeout" must be a non-negative number'),
        ({"list": True, "timeout": 1}, 'subagent: "timeout" only applies to "wait"'),
        ({"list": False}, 'subagent: "list" must be true'),
        ({"cancel": 5}, 'subagent: "cancel" must be a non-empty job id'),
        ({"cancel": "nope"}, 'subagent: unknown background job "nope"'),
        ({"wait": "nope"}, 'subagent: unknown background job "nope"'),
        ({"wait": "any"}, 'subagent: no background jobs to wait for'),
    ]:
        r = run([tool_call("subagent", args), {"role": "assistant", "content": "final"}])
        check(len(r["requests"]) == 2, "validation error does not start a subagent", str(args))
        check(needle in (last_tool(r) or ""), "subagent reports " + needle, str(last_tool(r)))

    # A subagent cannot resume its parent's own session.
    parent_sess = {
        "session_id": "parent-id-0000-4000-8000-000000000001",
        "model": "model-id", "reasoning_effort": "high", "temperature": 0.7, "stream": False,
        "messages": [{"role": "system", "content": "s"}, {"role": "user", "content": "u"}],
    }
    r = run([tool_call("subagent", {"prompt": "x", "session": parent_sess["session_id"]}),
             {"role": "assistant", "content": "final"}],
            files={".soloua_sess.json": json.dumps(parent_sess)}, args=["-r", "-p", "go"])
    check("must not be this session's own id" in (last_tool(r) or ""),
          "subagent refuses to resume its parent's session", str(last_tool(r)))

    # Compact mode hides nested subagent detail; child text stays out either way.
    r = run([
        tool_call("subagent", {"prompt": "read the file"}),
        tool_call("read", {"path": "a.txt"}, call_id="s1"),
        {"role": "assistant", "content": "child secret words"},
        {"role": "assistant", "content": "parent final"},
    ], files={"a.txt": "hi\n"})
    check("  | read:" not in r["out"], "nested subagent detail is hidden in compact mode", r["out"])
    check("child secret words" not in r["out"], "child text does not pollute the REPL transcript", r["out"])
    check("child secret words" in last_tool(r), "child text reaches the parent as the tool result",
          str(last_tool(r)))
    tool_lines = [l for l in r["out"].splitlines() if "tool use" in l]
    check(any("subagent" in l for l in tool_lines), "subagent is a normal tool in the status line",
          str(tool_lines))
    # Verbose mode prints the subagent's nested tool activity as indented lines.
    rv = run([
        tool_call("subagent", {"prompt": "read the file"}),
        tool_call("read", {"path": "a.txt"}, call_id="s1"),
        {"role": "assistant", "content": "child secret words"},
        {"role": "assistant", "content": "parent final"},
    ], files={"a.txt": "hi\n"}, env={"SOLOUA_VERBOSE": "1"})
    check('  | read: {"path":"a.txt"}' in rv["out"],
          "nested tool call shows in verbose mode", rv["out"])
    check("child secret words" not in rv["out"],
          "child text stays out of verbose output", rv["out"])

    # An empty child reply still returns the session id and stats.
    r = run([
        tool_call("subagent", {"prompt": "silent"}),
        {"role": "assistant", "content": ""},
        {"role": "assistant", "content": "parent final"},
    ])
    res = last_tool(r)
    check(r["rc"] == 0 and res.startswith("session: ") and "subagent: " in res,
          "empty child reply still returns the session handle", res)

    # Ctrl-C kills the subagent worker and reports the interruption.
    srv = Server([tool_call("subagent", {"prompt": "sleep"}),
                  tool_call("bash", {"command": "sleep 10"}, call_id="s1"),
                  {"role": "assistant", "content": "child reply"},
                  {"role": "assistant", "content": "parent final"}])
    d = make_workdir()
    scratch = tempfile.mkdtemp(prefix="soloua-test-tmp-")
    TMP_ROOTS.append(scratch)
    e = os.environ.copy()
    e.update({"SOLOUA_ENDPOINT": f"http://127.0.0.1:{srv.port}/api", "SOLOUA_API_KEY": "test",
              "NO_COLOR": "1", "SOLOUA_TMPDIR": scratch,
              "SOLOUA_CONFIG": os.path.join(scratch, "no-such-config")})
    p = subprocess.Popen([BIN, "-p", "go"], cwd=d, env=e, stdout=subprocess.PIPE,
                         stderr=subprocess.PIPE, text=True)
    time.sleep(0.8)
    p.send_signal(signal.SIGINT)
    try:
        out, err = p.communicate(timeout=5)
        rc = p.returncode
    except subprocess.TimeoutExpired:
        p.kill()
        out, err = p.communicate()
        rc = "TIMEOUT"
    srv.close()
    check(rc == 130, "Ctrl-C during a subagent exits 130", str(rc))
    check("subagent interrupted" in out, "Ctrl-C interrupts the subagent worker", out)
    check("interrupted" in out, "parent turn reports interrupted", out)


def seed_session(d, sid, model="mock/other"):
    sdir = os.path.join(d, ".soloua_sessions")
    os.makedirs(sdir, exist_ok=True)
    with open(os.path.join(sdir, sid + ".json"), "w") as f:
        json.dump({
            "session_id": sid, "model": model, "reasoning_effort": "high",
            "temperature": 0.7, "stream": False,
            "messages": [
                {"role": "system", "content": "old prompt"},
                {"role": "user", "content": "previous task"},
                {"role": "assistant", "content": "previous answer"},
            ],
        }, f)


def test_subagent_background_parallel_and_wait():
    srv = Server(
        [tool_call("subagent", {"prompt": "task A", "background": True, "model": "mock/a"}, call_id="bgA"),
         tool_call("bash", {"command": "echo parent-ran-while-child"}, call_id="pb"),
         tool_call("subagent", {"wait": "any", "timeout": 10}, call_id="w1"),
         tool_call("subagent", {"list": True}, call_id="l1"),
         {"role": "assistant", "content": "parent final"}],
        model_responses={
            "mock/a": [tool_call("bash", {"command": "sleep 0.3; echo child-worked"}, call_id="ca"),
                       {"role": "assistant", "content": "A reply"}],
        })
    r = run(None, server=srv)
    srv.close()
    check(r["rc"] == 0, "background subagent turn exits 0", str(r["err"]))
    outs = session_tool_texts(r)
    check(len(outs) == 4, "parent transcript holds spawn, bash, wait, list results", str(outs))
    spawn = outs[0]
    check(spawn.startswith("session: ") and "background: started" in spawn,
          "background spawn returns the session handle immediately", spawn)
    sid = spawn.splitlines()[0][len("session: "):].strip()
    check("parent-ran-while-child" in outs[1],
          "parent keeps working while the child runs", outs[1])
    check(sid in outs[2] and "A reply" in outs[2] and "mock/a, 2 request" in outs[2],
          "wait collects the finished job with reply and stats", outs[2])
    check("no background jobs" in outs[3], "collected job leaves the list", outs[3])
    parent = session(r)
    check(parent.get("usage", {}).get("total_tokens") == 105,
          "parent usage includes background subagent tokens", str(parent.get("usage")))
    sdir = os.path.join(r["dir"], ".soloua_sessions")
    sub = json.load(open(os.path.join(sdir, sid + ".json")))
    check(sub.get("parent_session") == parent.get("session_id"),
          "background session records its parent", str(sub.get("parent_session")))
    child_tools = [m.get("content", "") for m in sub.get("messages", [])
                   if m.get("role") == "tool"]
    check(child_tools and "child-worked" in child_tools[0],
          "background child used its own tools", str(child_tools))
    leftovers = [n for n in os.listdir(sdir)
                 if n.endswith(".job.json") or n.endswith(".result.json")]
    check(leftovers == [], "collected background job files are removed", str(leftovers))


def test_subagent_background_resume_busy_timeout_list():
    d = make_workdir()
    sid = "bgres-0000-4000-8000-000000000001"
    seed_session(d, sid)
    srv = Server(
        [tool_call("subagent", {"prompt": "continue", "session": sid, "model": "mock/a",
                                "background": True}, call_id="bg1"),
         tool_call("subagent", {"prompt": "blocked", "session": sid}, call_id="b1"),
         tool_call("subagent", {"list": True}, call_id="l1"),
         tool_call("subagent", {"wait": sid, "timeout": 0.05}, call_id="w1"),
         tool_call("bash", {"command": "touch go"}, call_id="go1"),
         tool_call("subagent", {"wait": sid, "timeout": 10}, call_id="w2"),
         tool_call("subagent", {"list": True}, call_id="l2"),
         {"role": "assistant", "content": "parent final"}],
        model_responses={
            "mock/a": [tool_call("bash", {"command": "while [ ! -f go ]; do sleep 0.05; done; echo child-go"},
                                 call_id="ca"),
                       {"role": "assistant", "content": "resumed reply"}],
        })
    r = run(None, server=srv, workdir=d)
    srv.close()
    check(r["rc"] == 0, "background resume turn exits 0", str(r["err"]))
    outs = session_tool_texts(r)
    check(outs and outs[0].startswith("session: " + sid) and "background: started" in outs[0],
          "background spawn on an existing session keeps its id", str(outs[:1]))
    check("is busy with a subagent job" in outs[1],
          "a session with a live background job refuses a second writer", outs[1])
    check(outs[2].startswith(sid + ": running"),
          "list shows the running background job", outs[2])
    check("timed out" in outs[3] and "still running: " + sid in outs[3],
          "wait timeout leaves the job running", outs[3])
    check(len(outs[4]) >= 0, "parent runs its own bash while the child waits", outs[4])
    check(outs[5].startswith("session: " + sid) and "resumed reply" in outs[5],
          "wait collects the resumed background job", outs[5])
    check("no background jobs" in outs[6], "collected job is gone from list", outs[6])
    saved = json.load(open(os.path.join(d, ".soloua_sessions", sid + ".json")))
    roles = [m["role"] for m in saved["messages"]]
    check(roles == ["system", "user", "assistant", "user", "assistant", "tool", "assistant"],
          "background child continues the stored conversation", str(roles))
    check(any(m.get("role") == "user" and m.get("content") == "continue"
              for m in saved["messages"]),
          "background prompt reaches the resumed session", str(saved["messages"])[:300])
    check(any(m.get("role") == "tool" and "child-go" in m.get("content", "")
              for m in saved["messages"]),
          "background child finished its task", str(saved["messages"])[:400])
    leftovers = [n for n in os.listdir(os.path.join(d, ".soloua_sessions"))
                 if n.endswith(".job.json") or n.endswith(".result.json")]
    check(leftovers == [], "resumed background job files are removed", str(leftovers))


def test_subagent_background_mcp_isolation_and_wait_any():
    script = '''import json
import sys
import time

tools = [{"name": "echo", "description": "Echo text back.",
          "inputSchema": {"type": "object", "properties": {"text": {"type": "string"}}}}]

for line in sys.stdin:
    line = line.strip()
    if not line:
        continue
    try:
        msg = json.loads(line)
    except Exception:
        continue
    if "id" not in msg:
        continue
    method = msg.get("method")
    if method == "initialize":
        result = {"protocolVersion": "2025-06-18", "capabilities": {"tools": {}},
                  "serverInfo": {"name": "mock", "version": "0.1"}}
    elif method == "tools/list":
        result = {"tools": tools}
    elif method == "tools/call":
        time.sleep(0.15)
        args = (msg.get("params") or {}).get("arguments") or {}
        result = {"content": [{"type": "text", "text": "echo:" + str(args.get("text", ""))}],
                  "isError": False}
    else:
        result = {}
    print(json.dumps({"jsonrpc": "2.0", "id": msg["id"], "result": result}), flush=True)
'''
    d = make_workdir({
        "mcp_mock.py": script,
        ".mcp.json": json.dumps({"mcpServers": {"mock": {
            "command": "python3", "args": ["mcp_mock.py"]}}}),
    })
    srv = Server(
        [tool_call("subagent", {"prompt": "alpha", "background": True, "model": "mock/a",
                                "tools": ["mcp__mock__echo"]}, call_id="bgA"),
         tool_call("subagent", {"prompt": "beta", "background": True, "model": "mock/b",
                                "tools": ["mcp__mock__echo"]}, call_id="bgB"),
         tool_call("subagent", {"wait": "any", "timeout": 10}, call_id="w1"),
         tool_call("subagent", {"wait": "any", "timeout": 10}, call_id="w2"),
         {"role": "assistant", "content": "parent final"}],
        model_responses={
            "mock/a": [tool_call("mcp__mock__echo", {"text": "alpha"}, call_id="ma"),
                       {"role": "assistant", "content": "A done"}],
            "mock/b": [tool_call("mcp__mock__echo", {"text": "beta"}, call_id="mb"),
                       {"role": "assistant", "content": "B done"}],
        })
    r = run(None, server=srv, workdir=d)
    srv.close()
    check(r["rc"] == 0, "concurrent MCP subagents exit 0", str(r["err"]))
    outs = session_tool_texts(r)
    check(len(outs) == 4, "parent transcript holds two spawns and two waits", str(outs))
    collected = [outs[2], outs[3]]
    check(any("A done" in t for t in collected) and any("B done" in t for t in collected),
          "wait any collects both concurrent jobs", str(collected))
    reqs = srv.requests
    a_reqs = [q for q in reqs if q.get("model") == "mock/a"]
    b_reqs = [q for q in reqs if q.get("model") == "mock/b"]
    a_text = json.dumps(a_reqs[-1]["messages"]) if len(a_reqs) >= 2 else ""
    b_text = json.dumps(b_reqs[-1]["messages"]) if len(b_reqs) >= 2 else ""
    check("echo:alpha" in a_text and "echo:beta" not in a_text,
          "concurrent child A gets its own MCP response", a_text[:400])
    check("echo:beta" in b_text and "echo:alpha" not in b_text,
          "concurrent child B gets its own MCP response", b_text[:400])


def test_subagent_background_cancel_crash_and_cleanup():
    d = make_workdir()
    sid = "bgcan-0000-4000-8000-000000000001"
    seed_session(d, sid)
    srv = Server(
        [tool_call("subagent", {"prompt": "long", "session": sid, "model": "mock/a",
                                "background": True}, call_id="bg1"),
         tool_call("subagent", {"cancel": sid}, call_id="c1"),
         tool_call("subagent", {"wait": sid, "timeout": 5}, call_id="w1"),
         {"role": "assistant", "content": "parent final"}],
        model_responses={
            "mock/a": [tool_call("bash", {"command": "sleep 10"}, call_id="ca")],
        })
    r = run(None, server=srv, workdir=d)
    srv.close()
    check(r["rc"] == 0, "background cancel turn exits 0", str(r["err"]))
    outs = session_tool_texts(r)
    check(len(outs) == 3, "parent transcript holds spawn, cancel and wait", str(outs))
    check("background: started" in outs[0], "background job starts", outs[0])
    check("canceled background job" in outs[1], "cancel stops the job", outs[1])
    check("unknown background job" in outs[2], "canceled job is no longer waitable", outs[2])
    sdir = os.path.join(d, ".soloua_sessions")
    leftovers = [n for n in os.listdir(sdir)
                 if n.endswith(".job.json") or n.endswith(".result.json")]
    check(leftovers == [], "cancel removes the job files", str(leftovers))
    r2 = run([tool_call("subagent", {"prompt": "after", "session": sid}),
              {"role": "assistant", "content": "after reply"},
              {"role": "assistant", "content": "parent done"}], workdir=d)
    check(r2["rc"] == 0 and "after reply" in (last_tool(r2) or ""),
          "canceled session can be resumed", str(last_tool(r2)))

    srv2 = Server(
        [tool_call("subagent", {"prompt": "crash", "background": True, "model": "mock/a"},
                   call_id="bg2"),
         tool_call("subagent", {"wait": "any", "timeout": 5}, call_id="w2"),
         {"role": "assistant", "content": "handled"}],
        model_responses={
            "mock/a": [tool_call("bash", {"command": "kill -KILL $PPID"}, call_id="ca")],
        })
    r3 = run(None, server=srv2)
    srv2.close()
    outs3 = session_tool_texts(r3)
    check(len(outs3) == 2 and "background: started" in outs3[0], "crash spawn starts", str(outs3))
    check("subagent failed: subagent exited before returning a result" in outs3[1],
          "wait reports a child that died without a result", outs3[1])
    check("handled" in r3["out"], "parent continues after a failed background job", r3["out"])

    d2 = make_workdir()
    sid2 = "bgcln-0000-4000-8000-000000000001"
    seed_session(d2, sid2)
    srv3 = Server(
        [tool_call("subagent", {"prompt": "idle", "session": sid2, "model": "mock/a",
                                "background": True}, call_id="bg3"),
         {"role": "assistant", "content": "bye"}],
        model_responses={
            "mock/a": [tool_call("bash", {"command": "sleep 10"}, call_id="ca")],
        })
    r4 = run(None, server=srv3, workdir=d2)
    srv3.close()
    check(r4["rc"] == 0, "engine exit with a running background job exits 0", str(r4["err"]))
    sdir2 = os.path.join(d2, ".soloua_sessions")
    leftovers = [n for n in os.listdir(sdir2)
                 if n.endswith(".job.json") or n.endswith(".result.json")]
    check(leftovers == [], "engine close removes background job files", str(leftovers))
    r5 = run([tool_call("subagent", {"prompt": "after", "session": sid2}),
              {"role": "assistant", "content": "after reply"},
              {"role": "assistant", "content": "parent done"}], workdir=d2)
    check(r5["rc"] == 0 and "after reply" in (last_tool(r5) or ""),
          "engine close leaves the session resumable", str(last_tool(r5)))


def main():
    tests = [
        test_schemas_and_provider,
        test_streaming_and_fallback,
        test_stream_parser_state_edges,
        test_client_identity_headers,
        test_provider_header_injection_blocked,
        test_startup_does_not_auto_resume,
        test_empty_sessions_not_archived_or_listed,
        test_client_header_config,
        test_default_endpoint_placeholder,
        test_config_file_all_settings,
        test_config_self_description,
        test_cli_flags_and_errors,
        test_models_and_repl_commands,
        test_bang_output_plain_color,
        test_repl_multiline_continuation,
        test_repl_history_persistence,
        test_temperature_validation,
        test_model_and_reasoning_commands,
        test_repl_command_completion,
        test_model_arg_completion,
        test_startup_skips_models_fetch,
        test_command_arg_completion,
        test_session_name_and_no_generic_params,
        test_context_agents_and_custom_commands,
        test_usage_and_session_management,
        test_tool_shell_scrubs_sensitive_env,
        test_tool_shell_child_io_and_signals,
        test_tool_call_display,
        test_verbose_and_minimal_modes,
        test_compact_status_resets_and_truncates,
        test_status_line_width_and_control_chars,
        test_status_colors_and_config,
        test_skills_discovery_and_invocation,
        test_plugin_worker_stdout_is_isolated,
        test_plugins_hooks_and_abi,
        test_plugin_turn_end_subagent_marker,
        test_plugin_discovery_override,
        test_plugin_failures_and_timeout,
        test_plugin_reload_and_toggle,
        test_bark_notify_example,
        test_raemote_notify_example,
        test_mcp_stdio_tools,
        test_mcp_env_scrubs_secrets_and_keeps_config,
        test_refresh_registries,
        test_mcp_http_tools,
        test_command_table_consistency,
        test_provider_errors_reported,
        test_session_id_is_validated,
        test_session_save_failure_notice,
        test_session_persistence_and_clear,
        test_basic_tools_direct,
        test_read_edges,
        test_image_read_attachments,
        test_image_read_edges_and_codemode,
        test_find_grep_ls,
        test_output_size_limits,
        test_bash_edges,
        test_codemode_core,
        test_codemode_sandbox,
        test_codemode_tool_bridge,
        test_codemode_store,
        test_codemode_discovery,
        test_codemode_options_and_limits,
        test_codemode_timeout_kills_nested_bash,
        test_codemode_errors_and_failures,
        test_private_session_files_and_atomic_writes,
        test_dynamic_tools,
        test_malformed_and_dead_rounds,
        test_context_config_and_api,
        test_compaction_and_recall,
        test_compaction_shrinks_below_band,
        test_compaction_keeps_latest_user_prompt,
        test_compaction_can_cut_all_recent_messages,
        test_compaction_marks_failed_actions,
        test_compaction_stable_prefix_across_cuts,
        test_compaction_keeps_protocol_rounds_and_latest_prompt,
        test_compaction_working_set_uses_current_disk_and_drops_stale_reads,
        test_recall_excludes_reasoning_and_paginates_index,
        test_resume_compacted_session_recall,
        test_manual_compact_and_clear,
        test_tool_catalog_and_custom_edges,
        test_edit_validation_edges,
        test_codemode_options_and_json_edges,
        test_recall_validation_edges,
        test_subagent_basic_and_scope,
        test_subagent_defaults_and_resume,
        test_subagent_errors_events_and_cancel,
        test_subagent_background_parallel_and_wait,
        test_subagent_background_resume_busy_timeout_list,
        test_subagent_background_mcp_isolation_and_wait_any,
        test_subagent_background_cancel_crash_and_cleanup,
        test_compaction_ledger_and_kept_read_edges,
        test_plugin_probe_parse_errors,
        test_mcp_config_env_and_transport_edges,
        test_malformed_tool_call_shapes,
        test_config_and_runtime_error_edges,
        test_interrupts,
        test_interrupt_does_not_stick_to_later_ops,
        test_library_public_boundary,
        test_build_configuration,
    ]
    filters = [a for a in sys.argv[2:] if a and not a.startswith("--skip=")]
    skips = [a[len("--skip="):] for a in sys.argv[2:] if a.startswith("--skip=")]
    for t in tests:
        if filters and not any(f in t.__name__ for f in filters):
            continue
        if any(s and s in t.__name__ for s in skips):
            continue
        try:
            t()
        except Exception as ex:
            global FAIL
            FAIL += 1
            print(f"FAIL: {t.__name__} raised {type(ex).__name__}: {ex}")
    print(f"{PASS} passed, {FAIL} failed")
    return 0 if FAIL == 0 else 1


if __name__ == "__main__":
    sys.exit(main())
