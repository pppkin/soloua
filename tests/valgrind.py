#!/usr/bin/env python3
# Copyright (C) 2026 Soloua authors
# SPDX-License-Identifier: LGPL-3.0-or-later

"""Run a fast memory-checked subset of the end-to-end tests under Valgrind.

Usage: python3 tests/valgrind.py [--full] [path-to-soloua-debug] [test-filter ...]

With no filters it runs the smoke subset below. Pass test-name substrings to
run other tests, e.g. `test_codemode test_mcp`. With --full it runs the whole
suite except wall-clock timeout tests, tracks inherited file descriptors, and
follows exec'd soloua children such as the plugin worker.
"""
import glob
import os
import re
import shlex
import shutil
import subprocess
import sys
import tempfile
from concurrent.futures import ThreadPoolExecutor

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
SMOKE = [
    "test_schemas_and_provider",
    "test_config_self_description",
    "test_cli_flags_and_errors",
    "test_models_and_repl_commands",
    "test_context_agents_and_custom_commands",
    "test_tool_shell_scrubs_sensitive_env",
    "test_skills_discovery_and_invocation",
    "test_mcp_stdio_tools",
    "test_mcp_http_tools",
    "test_provider_errors_reported",
    "test_session_persistence_and_clear",
    "test_basic_tools_direct",
    "test_read_edges",
    "test_find_grep_ls",
    "test_bash_edges",
    "test_codemode_core",
    "test_codemode_sandbox",
    "test_codemode_tool_bridge",
    "test_codemode_store",
    "test_codemode_discovery",
    "test_codemode_errors_and_failures",
    "test_malformed_and_dead_rounds",
]

# Wall-clock timeout tests are too tight when every process runs under Valgrind.
TIMING_TESTS = [
    "test_codemode_options_and_limits",
    "test_codemode_options_and_json_edges",
    "test_dynamic_tools",
    "test_interrupts",
    "test_plugin_failures_and_timeout",
]


def main():
    args = sys.argv[1:]
    full = "--full" in args
    args = [a for a in args if a != "--full"]
    binary = os.path.abspath(args[0] if args else "./soloua-debug")
    filters = args[1:] or ([None] if full else SMOKE)
    vg = shutil.which("valgrind")
    if not vg:
        print("valgrind not found in PATH", file=sys.stderr)
        return 2
    if not os.path.isfile(binary):
        print(f"binary not found: {binary}", file=sys.stderr)
        return 2

    logs = tempfile.mkdtemp(prefix="soloua-valgrind-")
    wrapper = os.path.join(logs, "soloua-vg")
    opts = ["--leak-check=full", "--show-leak-kinds=definite,indirect",
            "--errors-for-leak-kinds=definite,indirect", "--track-origins=yes",
            "--track-fds=yes", "--error-exitcode=99"]
    if full:
        opts += ["--trace-children=yes",
                 "--trace-children-skip=/bin/*,/usr/bin/*,/usr/local/bin/*,/tmp/*"]
    cmd = [vg] + opts + [f"--log-file={logs}/vg.%p.log", binary]
    # Tests may override HOME; keep Valgrind's cached debuginfo available.
    cache = os.environ.get("DEBUGINFOD_CACHE_PATH")
    if not cache and os.environ.get("HOME"):
        cache = os.path.join(os.environ["HOME"], ".cache", "debuginfod_client")
    with open(wrapper, "w") as f:
        f.write("#!/bin/sh\n")
        if cache:
            f.write("export DEBUGINFOD_CACHE_PATH=%s\n" % shlex.quote(cache))
        f.write("exec " + " ".join(shlex.quote(x) for x in cmd) + ' "$@"\n')
    os.chmod(wrapper, 0o755)

    env = os.environ.copy()
    env["NO_COLOR"] = "1"
    env["SOLOUA_TEST_TIMEOUT"] = "90"
    script = os.path.join(ROOT, "tests", "soloua_tests.py")

    def run_one(test_filter):
        cmd = [sys.executable, script, wrapper]
        if test_filter:
            cmd.append(test_filter)
        elif full:
            cmd += [f"--skip={name}" for name in TIMING_TESTS]
        p = subprocess.run(cmd, cwd=ROOT, env=env, capture_output=True, text=True)
        return test_filter or "all", p.returncode, p.stdout, p.stderr

    jobs = min(len(filters), os.cpu_count() or 1)
    with ThreadPoolExecutor(max_workers=jobs) as pool:
        results = list(pool.map(run_one, filters))
    rc = 0
    for test_filter, code, out, err in results:
        rc |= code
        if code:
            print(f"FAIL: {test_filter}\n{out}{err}")
        else:
            summary = out.strip().splitlines()[-1] if out.strip() else "no tests matched"
            print(f"{test_filter}: {summary}")

    bad = []
    summaries = 0
    files = sorted(glob.glob(os.path.join(logs, "vg.*.log")))
    for path in files:
        with open(path, errors="replace") as f:
            text = f.read()
        # These test fixtures crash or kill a worker on purpose.
        if "/crash_open.so" in text or "/crash_closed.so" in text:
            continue
        m = re.search(r"ERROR SUMMARY: (\d+) errors", text)
        if m:
            summaries += 1
        errors = int(m.group(1)) if m else 0
        fd_reports = len(re.findall(r"Open file descriptor \d+:", text))
        mem_errors = max(0, errors - fd_reports)
        leaked = False
        for kind in ("definitely", "indirectly"):
            lm = re.search(kind + r" lost: (\d+) bytes", text)
            if lm and int(lm.group(1)):
                leaked = True
        fm = re.search(r"FILE DESCRIPTORS: (\d+) open", text)
        terminated = "Process terminating with default action of signal" in text
        fd_leak = bool(fm) and int(fm.group(1)) > 3 and not terminated
        if mem_errors or leaked or fd_leak:
            bad.append((path, text))

    print(f"valgrind: {len(files)} process logs ({summaries} completed), "
          f"{len(bad)} with memory errors, definite leaks, or fd leaks")
    for path, text in bad:
        print(f"--- {path}")
        shown = 0
        for line in text.splitlines():
            if re.search(r"Invalid |uninitialised|Conditional jump|"
                         r"definitely lost|indirectly lost|ERROR SUMMARY|"
                         r"FILE DESCRIPTORS|Open file descriptor|"
                         r"at 0x|by 0x", line):
                print(line)
                shown += 1
                if shown >= 40:
                    print("...")
                    break
    if rc or bad:
        print(f"valgrind logs kept in {logs}")
        return 1
    shutil.rmtree(logs, ignore_errors=True)
    return 0


if __name__ == "__main__":
    sys.exit(main())
