#!/usr/bin/env python3
"""Run a fast memory-checked subset of the end-to-end tests under Valgrind.

Usage: python3 tests/valgrind.py [path-to-soloua-debug] [test-filter ...]

With no filters it runs the smoke subset below. Pass test-name substrings to
run other tests, e.g. `test_codemode test_mcp`.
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


def main():
    binary = os.path.abspath(sys.argv[1] if len(sys.argv) > 1 else "./soloua-debug")
    filters = sys.argv[2:] or SMOKE
    vg = shutil.which("valgrind")
    if not vg:
        print("valgrind not found in PATH", file=sys.stderr)
        return 2
    if not os.path.isfile(binary):
        print(f"binary not found: {binary}", file=sys.stderr)
        return 2

    logs = tempfile.mkdtemp(prefix="soloua-valgrind-")
    wrapper = os.path.join(logs, "soloua-vg")
    with open(wrapper, "w") as f:
        f.write("#!/bin/sh\nexec %s "
                "--leak-check=full --show-leak-kinds=definite,indirect "
                "--errors-for-leak-kinds=definite,indirect --track-origins=yes "
                "--error-exitcode=99 --log-file=%s/vg.%%p.log %s \"$@\"\n" %
                (shlex.quote(vg), shlex.quote(logs), shlex.quote(binary)))
    os.chmod(wrapper, 0o755)

    env = os.environ.copy()
    env["NO_COLOR"] = "1"
    script = os.path.join(ROOT, "tests", "soloua_tests.py")

    def run_one(test_filter):
        p = subprocess.run([sys.executable, script, wrapper, test_filter],
                           cwd=ROOT, env=env, capture_output=True, text=True)
        return test_filter, p.returncode, p.stdout, p.stderr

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
        m = re.search(r"ERROR SUMMARY: (\d+) errors", text)
        if m:
            summaries += 1
        errors = int(m.group(1)) if m else 0
        leaked = False
        for kind in ("definitely", "indirectly"):
            lm = re.search(kind + r" lost: (\d+) bytes", text)
            if lm and int(lm.group(1)):
                leaked = True
        if errors or leaked:
            bad.append((path, text))

    print(f"valgrind: {len(files)} process logs ({summaries} completed), "
          f"{len(bad)} with memory errors or definite leaks")
    for path, text in bad:
        print(f"--- {path}")
        shown = 0
        for line in text.splitlines():
            if re.search(r"Invalid |uninitialised|Conditional jump|"
                         r"definitely lost|indirectly lost|ERROR SUMMARY|"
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
