#!/usr/bin/env python3
"""Lint: thread-local variables in runtime/ are read through accessors.

Green tasks migrate between OS threads. A compiler may compute a
_Thread_local's address once and reuse it after a task has moved, so task
code reading one directly can read or write ANOTHER thread's copy: the RC
allocator's thread cache did exactly that once (safepoint_task_once). Task
code must go through a noinline accessor with an asm barrier
(SL_RT_TLS_ADDR_FN, sl_rc_tls_cache_addr, ...), read inside a preempt
bracket.

Direct uses are fine where no task can be running: the worker loop, signal
handlers, pool start-up. Those are listed in tls_raw_uses.txt by file,
function and variable. This fails on any direct use not in that list, so a
new one is a decision someone made and wrote down, not an accident.

Usage: python3 tests/tls_lint.py            check (run by run_tests.sh)
       python3 tests/tls_lint.py --update   rewrite the list, after review
"""

import glob
import os
import re
import sys

ROOT = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..")
BASELINE = os.path.join(os.path.dirname(os.path.abspath(__file__)),
                        "tls_raw_uses.txt")

DECL = re.compile(r'^\s*(?:static\s+|SL_API\s+)?_Thread_local\s+[^;=]*?'
                  r'\b([A-Za-z_]\w*)\s*(?:\[[^\]]*\])?\s*(?:=[^;]*)?;')
FN_START = re.compile(r'^(?:[A-Za-z_][\w\s\*\(\)]*?)\b([A-Za-z_]\w*)\s*\([^;]*$')


def strip(text):
    """Comments and string literals out, line count kept."""
    text = re.sub(r'/\*.*?\*/', lambda m: "\n" * m.group(0).count("\n"),
                  text, flags=re.S)
    text = re.sub(r'//[^\n]*', '', text)
    return re.sub(r'"(?:\\.|[^"\\\n])*"', '""', text)


def scan():
    files = sorted(glob.glob(os.path.join(ROOT, "runtime", "*.c")))
    texts = {f: strip(open(f).read()).split("\n") for f in files}
    tls = {}
    for f, lines in texts.items():
        for i, line in enumerate(lines, 1):
            m = DECL.match(line)
            if m:
                tls.setdefault(m.group(1), set()).add((f, i))
    uses = {}
    for f, lines in texts.items():
        rel = os.path.relpath(f, ROOT)
        cur, noinline, depth = None, False, 0
        for i, code in enumerate(lines, 1):
            if depth == 0:
                m = FN_START.match(code)
                if m and not code.lstrip().startswith("#"):
                    cur = m.group(1)
                    noinline = "noinline" in " ".join(lines[max(0, i - 3):i])
            depth += code.count("{") - code.count("}")
            for v, sites in tls.items():
                if not re.search(r'\b%s\b' % re.escape(v), code):
                    continue
                if (f, i) in sites or code.strip().startswith("#"):
                    continue
                if "SL_RT_TLS_ADDR_FN" in code:
                    continue
                # sizeof(x) does not read x
                if not re.search(r'\b%s\b' % re.escape(v),
                                 re.sub(r'sizeof\s*\(\s*%s\s*\)' % re.escape(v),
                                        '', code)):
                    continue
                if depth > 0 and noinline:
                    continue
                where = cur if depth > 0 else "<file-scope>"
                uses.setdefault((rel, where, v), i)
    return uses


def main():
    uses = scan()
    keys = sorted(uses)
    if "--update" in sys.argv:
        with open(BASELINE, "w") as out:
            out.write("# Direct _Thread_local uses reviewed as safe (no task\n"
                      "# runs there). file function variable. tests/tls_lint.py\n"
                      "# says why the list exists; --update rewrites it.\n")
            for k in keys:
                out.write("%s %s %s\n" % k)
        print("wrote %d entries to %s" % (len(keys), os.path.relpath(BASELINE, ROOT)))
        return 0
    allowed = set()
    for line in open(BASELINE):
        line = line.strip()
        if line and not line.startswith("#"):
            allowed.add(tuple(line.split()))
    new = [k for k in keys if k not in allowed]
    if new:
        print("FAIL direct _Thread_local use outside an accessor "
              "(see tests/tls_lint.py):")
        for k in new:
            print("  %s:%d in %s: %s" % (k[0], uses[k], k[1], k[2]))
        return 1
    print("PASS thread-locals read through accessors (%d reviewed uses)"
          % len(keys))
    return 0


if __name__ == "__main__":
    sys.exit(main())
