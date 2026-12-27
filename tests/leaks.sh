#!/bin/sh
# Every test under --mem-verify (zero live RC blocks at exit), from the repo
# root. A leak fails unless the test is in tests/leaks_allow.txt with its
# reason; a listed test that comes back clean is reported for removal.
# Before checking, main waits up to 2 s for spawned tasks to finish
# (sl_rt_verify_wait); a test whose tasks are still running then (a server
# loop) is reported BUSY: what is live is theirs, so it is not judged.
#
#   tests/leaks.sh [jobs]        LEAK_TESTS="a b" to run only those
#
# Tests that need fixtures this script does not build (the package-manager
# tests) are skipped.
set -u

if [ "${1:-}" = "--one" ]; then
    # worker: one test. Args: --one NAME WORKDIR
    name=$2; work=$3
    bin="$work/$name"
    if ! ./slangc --mem-verify "tests/$name/main.sl" -o "$bin" >"$bin.build" 2>&1; then
        echo "$name build"; exit 0
    fi
    inp=/dev/null
    [ -f "tests/$name/stdin.txt" ] && inp="tests/$name/stdin.txt"
    timeout 120 "$bin" <"$inp" >"$bin.out" 2>"$bin.err"
    live=$(grep -o 'slang-mem-verify FAIL: live=[0-9]*' "$bin.err" | head -1 | sed 's/.*=//')
    busy=$(grep -o 'slang-mem-verify BUSY: [0-9]*' "$bin.err" | head -1 | sed 's/.*: //')
    if grep -q 'slang-mem-verify FAIL: str ' "$bin.err"; then echo "$name str"
    elif [ -n "$live" ]; then echo "$name leak $live"
    elif [ -n "$busy" ]; then echo "$name busy $busy"
    else echo "$name clean"; fi
    rm -f "$bin" "$bin.gen.c"; rm -rf "$bin.dSYM"
    exit 0
fi

jobs=${1:-4}
work=$(mktemp -d "${TMPDIR:-/tmp}/slang_leaks.XXXXXX")
trap 'rm -rf "$work"' EXIT
allow=tests/leaks_allow.txt

# tests/ffi* link the C fixture library, as in run_tests.sh.
if ! cc -std=c11 -O2 -c tests/ffi/lib.c -o "$work/lib.o" ||
        ! ar rcs "$work/libslffi.a" "$work/lib.o"; then
    echo "FAIL ffi (fixture library failed to build)"
    exit 1
fi
LIBRARY_PATH="$work${LIBRARY_PATH:+:$LIBRARY_PATH}"
export LIBRARY_PATH
skip=" pkgpin pkgsubdir pkgtrans "

if [ -n "${LEAK_TESTS:-}" ]; then
    names=$LEAK_TESTS
else
    names=""
    for d in tests/*/; do
        n=$(basename "$d")
        case "$n" in (fail_*|runtime) continue ;; esac
        case "$skip" in (*" $n "*) continue ;; esac
        [ -f "$d/main.sl" ] && names="$names $n"
    done
fi

for n in $names; do echo "$n"; done |
    xargs -P "$jobs" -I{} sh "$0" --one {} "$work" >"$work/results"

fail=0
while read -r name status live; do
    listed=0
    grep -q "^$name[[:space:]]" "$allow" && listed=1
    case "$status" in
    (leak)
        if [ "$listed" -eq 1 ]; then
            echo "ALLOWED $name ($live live)"
        else
            echo "FAIL $name: $live RC blocks live at exit"
            fail=1
        fi ;;
    (build)
        echo "FAIL $name: --mem-verify build failed"; fail=1 ;;
    (str)
        # sl_str_is_rc: a str that is neither a literal nor a live block
        echo "FAIL $name: a str slang did not allocate, or already freed"
        fail=1 ;;
    (busy)
        # tasks still running at exit (after main gave them 2 s): the live
        # count is theirs and cannot be judged; not a failure
        echo "BUSY $name ($live task(s) still running at exit)" ;;
    (clean)
        [ "$listed" -eq 1 ] && echo "CLEAN $name (listed in $allow: remove it)" ;;
    esac
done <"$work/results"
total=$(wc -l <"$work/results" | tr -d ' ')
clean=$(grep -c ' clean$' "$work/results" || true)
echo "$clean of $total tests end with no live RC blocks"
if [ "$fail" -eq 0 ]; then echo "no unexpected leaks"; else echo "unexpected leaks"; fi
exit "$fail"
