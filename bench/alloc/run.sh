#!/bin/sh
# CPU time of five small backend-style programs, most of whose time goes to
# short-lived strings, lists and maps (heap-cost-design.md), built by two
# compilers and run in ABBA rounds on one worker. Prints the best of each.
#
#     sh bench/alloc/run.sh ./old/slangc ./new/slangc [rounds]
set -eu
a=$1; b=$2; rounds=${3:-6}
here=$(cd "$(dirname "$0")" && pwd)
TMP=$(mktemp -d "${TMPDIR:-/tmp}/alloc-bench.XXXXXX")
trap 'rm -rf "$TMP"' EXIT
progs="orders reshape words logs page"
for p in $progs; do
    "$a" "$here/$p/main.sl" -o "$TMP/A.$p" >/dev/null
    "$b" "$here/$p/main.sl" -o "$TMP/B.$p" >/dev/null
done
python3 - "$TMP" "$rounds" $progs <<'PY'
import os, resource, subprocess, sys
tmp, rounds, progs = sys.argv[1], int(sys.argv[2]), sys.argv[3:]
env = dict(os.environ, SLANG_WORKERS="1")
best, out = {}, {}
def cpu():
    r = resource.getrusage(resource.RUSAGE_CHILDREN)
    return r.ru_utime + r.ru_stime
for r in range(rounds):
    for p in progs:
        for side in ("AB" if r % 2 else "BA"):
            t = cpu()
            o = subprocess.run([f"{tmp}/{side}.{p}"], env=env, check=True,
                               capture_output=True).stdout
            t = cpu() - t
            best[p, side] = min(t, best.get((p, side), t))
            if out.setdefault(p, o) != o:
                sys.exit(f"{p}: the two builds print different things")
print(f"{'program':9} {'A_ms':>7} {'B_ms':>7} {'B/A':>6}")
for p in progs:
    x, y = best[p, "A"] * 1000, best[p, "B"] * 1000
    print(f"{p:9} {x:7.0f} {y:7.0f} {y / x:6.2f}")
PY
