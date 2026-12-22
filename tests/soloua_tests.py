#!/usr/bin/env python3
"""Offline end-to-end tests for Soloua. No network, no API key.

Usage: python3 tests/soloua_tests.py [path-to-soloua]
"""
import atexit
import json
import os
import shutil
import signal
import subprocess
import sys
import tempfile
import threading
import time
from http.server import BaseHTTPRequestHandler, HTTPServer

BIN = os.path.abspath(sys.argv[1] if len(sys.argv) > 1 else "./soloua")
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

    def do_GET(self):
        if self.path.endswith("/models"):
            self._send(200, {"object": "list", "data": self.server.models})
        else:
            self._send(404, {"error": "not found"})

    def do_POST(self):
        n = int(self.headers.get("Content-Length", "0"))
        raw = self.rfile.read(n) if n else b""
        try:
            obj = json.loads(raw.decode())
        except Exception:
            obj = {"raw": raw.decode(errors="replace")}
        self.server.requests.append(obj)
        i = self.server.index
        self.server.index += 1
        if i < len(self.server.responses):
            msg = self.server.responses[i]
        else:
            msg = {"role": "assistant", "content": "done"}
        self._send(200, {
            "id": "mock-response",
            "model": "mock/model",
            "choices": [{"index": 0, "message": msg, "finish_reason": "stop"}],
            "usage": {"prompt_tokens": 10, "completion_tokens": 5, "total_tokens": 15},
        })


class Server:
    def __init__(self, responses=None, models=None):
        self.httpd = HTTPServer(("127.0.0.1", 0), Handler)
        self.httpd.responses = responses or []
        self.httpd.models = models or [{"id": "mock/model"}, {"id": "mock/other"}]
        self.httpd.requests = []
        self.httpd.index = 0
        self.thread = threading.Thread(target=lambda: self.httpd.serve_forever(poll_interval=0.02), daemon=True)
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
        server=None, timeout=20):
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
    if env:
        e.update(env)
    argv = [BIN] + (args if args is not None else ["go"])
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


def cm(code, **kw):
    r = run([tool_call("codemode", {"code": code}), {"role": "assistant", "content": "final"}], **kw)
    r["result"] = last_tool(r)
    return r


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
    check(names == ["read", "write", "edit", "bash", "grep", "find", "ls", "define_tool", "codemode"],
          "all built-in tools declared to model", str(names))
    check(req.get("tool_choice") == "auto", "tool_choice auto")
    check(req.get("stream") is False, "stream false")
    check("codemode_store" not in req, "session store is not sent to provider")
    check("Agent Soloua ready" in r["err"], "non-interactive banner goes to stderr")
    contains(r["out"], "hello", "assistant content printed")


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
    contains(r["out"], "direct-2", "!cmd runs shell directly")
    contains(r["out"], "[exit 0]", "!cmd reports exit marker")


def test_session_persistence_and_clear():
    # First process stores a value and sets a model.
    srv = Server([tool_call("codemode", {"code": 'store("k", {v=42}); return "saved"'}),
                  {"role": "assistant", "content": "ok"}])
    r = run(None, server=srv)
    srv.close()
    check(r["rc"] == 0, "store turn exits 0")
    check(session(r).get("codemode_store") == {"k": {"v": 42}}, "codemode store saved in session",
          str(session(r).get("codemode_store")))
    # Second process resumes the session and can load the store.
    srv2 = Server([tool_call("codemode", {"code": 'return load("k")'}),
                   {"role": "assistant", "content": "ok"}])
    r2 = run(None, server=srv2, workdir=r["dir"])
    srv2.close()
    check(len(r2["requests"][0]["messages"]) >= 4, "resumed session carries prior messages",
          str(len(r2["requests"][0]["messages"])))
    contains(last_tool(r2), '"v":42', "stored value loads in a later process")
    # /clear keeps system prompt and resets messages + codemode store.
    r3 = run(None, args=[], server=Server([]), workdir=r["dir"],
             input_text="/clear\n/quit\n")
    r3["server"].close()
    s = session(r3)
    check(len(s["messages"]) == 1 and s["messages"][0]["role"] == "system",
          "/clear keeps only the system message", str([m.get("role") for m in s["messages"]]))
    check(s.get("codemode_store") == {}, "/clear clears codemode store")


# ---------------------------------------------------------------------------
# Basic tools
# ---------------------------------------------------------------------------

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


def test_read_edges():
    files = {
        "lines.txt": "".join(f"L{i}\n" for i in range(1, 2101)),
        "long.txt": "x" * 60000 + "\n",
        "empty.txt": "",
        "crlf.txt": "\ufeffa\r\nb\r\nc\r\n",
        "multi.txt": "foo foo baz\n",
    }
    cases = [
        (tool_call("read", {"path": "lines.txt"}), "Showing lines 1-2000 of 2100. Use offset=2001", "read truncates at 2000 lines"),
        (tool_call("read", {"path": "lines.txt", "offset": 2100}), "L2100", "read offset at EOF"),
        (tool_call("read", {"path": "lines.txt", "offset": 9999}), "is beyond end of file (2100 lines total)", "read offset beyond end errors"),
        (tool_call("read", {"path": "long.txt"}), "exceeds 50.0KB limit", "read long line gives fallback"),
        (tool_call("read", {"path": "empty.txt"}), "", "read empty file"),
        (tool_call("read", {"path": "missing.txt"}), "Could not read file: missing.txt", "read missing file errors"),
        (tool_call("edit", {"path": "crlf.txt", "edits": [{"oldText": "b", "newText": "BEE"}]}), "Successfully replaced 1 block(s)", "edit CRLF+BOM"),
        (tool_call("edit", {"path": "multi.txt", "edits": [{"oldText": "foo", "newText": "X"}]}), "matches 2 places", "edit requires unique match"),
        (tool_call("edit", {"path": "multi.txt", "edits": [{"oldText": "zzz", "newText": "X"}]}), "not found", "edit missing oldText"),
        (tool_call("edit", {"path": "multi.txt", "edits": [{"oldText": "foo foo", "newText": "X"}, {"oldText": "foo baz", "newText": "Y"}]}), "edits overlap", "edit rejects overlap"),
        (tool_call("edit", {"path": "multi.txt", "oldText": "baz", "newText": "Z"}), "Successfully replaced", "edit legacy single form"),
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


def test_codemode_errors_and_failures():
    # syntax error
    r = cm("this is not lua")
    contains(r["result"], "Script failed", "syntax error fails script")
    contains(r["result"], "Script error:", "syntax error has Script error")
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
    check(len(sess.get("custom_tools", [])) == 1 and sess["custom_tools"][0]["name"] == "word_count",
          "custom tools persisted in session", str(sess.get("custom_tools")))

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
    r = run([], args=[], input_text="/clear\n/quit\n", workdir=d)
    check([x["name"] for x in session(r).get("custom_tools", [])] == ["inc"], "/clear keeps custom tools")
    r = run([tool_call("inc", {"n": 4}, "p2"), {"role": "assistant", "content": "ok"}], workdir=d)
    contains(tool_messages(r)[0], "5", "custom tool persists across sessions")
    r = run([
        tool_call("define_tool", {"name": "inc", "description": "Double.", "code": "return args.n * 2"}, "p3"),
        tool_call("inc", {"n": 4}, "p4"),
        {"role": "assistant", "content": "ok"},
    ], workdir=d)
    msgs = tool_messages(r)
    contains(msgs[-2], 'Updated custom tool "inc"', "define_tool can replace an existing custom tool")
    contains(msgs[-1], "8", "replaced custom tool runs new code")

    # Invalid definitions are rejected.
    bad_cases = [
        ({"name": "read", "description": "x", "code": "return 1"}, "conflicts with built-in"),
        ({"name": "bad-name", "description": "x", "code": "return 1"}, "name must be"),
        ({"name": "p_bad", "description": "x", "parameters": [], "code": "return 1"}, "parameters"),
        ({"name": "blank", "description": "x", "code": "  \n  "}, "must not be blank"),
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


def test_interrupts():
    # SIGINT during an infinite codemode loop
    srv = Server([tool_call("codemode", {"code": "while true do end"}),
                  {"role": "assistant", "content": "done"}])
    d = make_workdir()
    scratch = tempfile.mkdtemp(prefix="soloua-test-tmp-")
    TMP_ROOTS.append(scratch)
    e = os.environ.copy()
    e.update({"SOLOUA_ENDPOINT": f"http://127.0.0.1:{srv.port}/api", "NO_COLOR": "1", "SOLOUA_TMPDIR": scratch})
    p = subprocess.Popen([BIN, "go"], cwd=d, env=e, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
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
    p = subprocess.Popen([BIN, "go"], cwd=d, env=e, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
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


def main():
    tests = [
        test_schemas_and_provider,
        test_models_and_repl_commands,
        test_session_persistence_and_clear,
        test_basic_tools_direct,
        test_read_edges,
        test_find_grep_ls,
        test_bash_edges,
        test_codemode_core,
        test_codemode_sandbox,
        test_codemode_tool_bridge,
        test_codemode_store,
        test_codemode_discovery,
        test_codemode_options_and_limits,
        test_codemode_errors_and_failures,
        test_dynamic_tools,
        test_malformed_and_dead_rounds,
        test_interrupts,
    ]
    for t in tests:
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
