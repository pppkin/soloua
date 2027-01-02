#!/usr/bin/env python3
# Copyright (C) 2026 Soloua authors
# SPDX-License-Identifier: LGPL-3.0-or-later

"""Summarize gcov line and branch coverage for the `make coverage` build.

The coverage build defines SOLOUA_COVERAGE, so fork children that end with
_exit call __gcov_dump() before leaving. This script reads gcov JSON output
and enforces the aggregate floors below to catch coverage regressions.
"""
import glob
import gzip
import json
import os
import shutil
import subprocess
import sys
import tempfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
SRCS = ["main.c", "engine.c", "config.c", "provider.c", "session.c", "skills.c",
        "agent.c", "ops.c", "util.c", "tools.c", "codemode.c", "subagent.c", "tuck.c",
        "mcp.c", "plugin.c"]

# Aggregate floors, in percent. Update deliberately when coverage changes.
MIN_LINE = 90.0
MIN_BRANCH = 64.0


def main():
    gcov = shutil.which("gcov")
    if not gcov:
        print("gcov not found in PATH", file=sys.stderr)
        return 2
    gcda = sorted(glob.glob(os.path.join(ROOT, "*.gcda")))
    if not gcda:
        print("no .gcda files; run a --coverage build first", file=sys.stderr)
        return 2

    lines = {name: [0, 0] for name in SRCS}    # total, covered
    branches = {name: [0, 0] for name in SRCS}
    tmp = tempfile.mkdtemp(prefix="soloua-gcov-")
    env = os.environ.copy()
    env["LC_ALL"] = "C"
    try:
        for path in gcda:
            p = subprocess.run([gcov, "-j", "-b", "-o", ROOT, path],
                               cwd=tmp, env=env, capture_output=True, text=True)
            if p.returncode != 0:
                print(p.stdout + p.stderr, file=sys.stderr)
                return 2
        for path in sorted(glob.glob(os.path.join(tmp, "*.gcov.json.gz"))):
            with gzip.open(path, "rt") as f:
                data = json.load(f)
            for src in data.get("files", []):
                name = os.path.basename(src.get("file", ""))
                if name not in lines:
                    continue
                for line in src.get("lines", []):
                    lines[name][0] += 1
                    if line.get("count", 0) > 0:
                        lines[name][1] += 1
                    for br in line.get("branches", []):
                        branches[name][0] += 1
                        if br.get("count", 0) > 0:
                            branches[name][1] += 1
    finally:
        shutil.rmtree(tmp, ignore_errors=True)

    def pct(cov, total, suffix=""):
        if not total:
            return "-"
        return f"{100.0 * cov / total:.1f}%{suffix}"

    print(f"{'file':<12} {'lines':>16} {'branches':>16}")
    tl = [0, 0]
    tb = [0, 0]
    for name in SRCS:
        lt, lc = lines[name]
        bt, bc = branches[name]
        tl[0] += lt
        tl[1] += lc
        tb[0] += bt
        tb[1] += bc
        print(f"{name:<12} {pct(lc, lt, f' ({lc}/{lt})'):>16} "
              f"{pct(bc, bt, f' ({bc}/{bt})'):>16}")
    print(f"{'total':<12} {pct(tl[1], tl[0], f' ({tl[1]}/{tl[0]})'):>16} "
          f"{pct(tb[1], tb[0], f' ({tb[1]}/{tb[0]})'):>16}")

    line_pct = 100.0 * tl[1] / tl[0] if tl[0] else 0.0
    branch_pct = 100.0 * tb[1] / tb[0] if tb[0] else 0.0
    bad = False
    if line_pct < MIN_LINE:
        print(f"coverage: line coverage {line_pct:.1f}% below {MIN_LINE:.1f}%")
        bad = True
    if branch_pct < MIN_BRANCH:
        print(f"coverage: branch coverage {branch_pct:.1f}% below {MIN_BRANCH:.1f}%")
        bad = True
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
