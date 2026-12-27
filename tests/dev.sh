#!/bin/sh
# Every test program built with --dev, from the repo root: what `zokor watch`
# uses. A dev build is split into units and compiled at -O0, so it can fail
# where the normal build passes: a declaration the units do not get, a frame
# too big for the stack. Each program must exit 0 and print its expected.txt,
# as in run_tests.sh.
#
#   tests/dev.sh [jobs]        DEV_TESTS="a b" to run only those
#                              DEV_FLAGS="" for the normal build, or any
#                              other slangc flags in place of --dev
#
# Tests that need fixtures this script does not build (the package-manager
# tests) are skipped.
set -u
flags=${DEV_FLAGS---dev}

if [ "${1:-}" = "--one" ]; then
    # worker: one test. Args: --one NAME WORKDIR
    name=$2; work=$3
    bin="$work/$name"
    # shellcheck disable=SC2086
    if ! ./slangc $flags "tests/$name/main.sl" -o "$bin" >"$bin.build" 2>&1; then
        echo "$name build"; exit 0
    fi
    inp=/dev/null
    [ -f "tests/$name/stdin.txt" ] && inp="tests/$name/stdin.txt"
    timeout 120 "$bin" <"$inp" >"$bin.out" 2>"$bin.err"
    code=$?
    if [ "$code" -ne 0 ]; then echo "$name exit $code"
    elif ! diff "tests/$name/expected.txt" "$bin.out" >"$bin.diff"; then
        echo "$name output"
    else echo "$name ok"; fi
    rm -f "$bin" "$bin".*.c; rm -rf "$bin.dSYM"
    exit 0
fi

jobs=${1:-4}
work=$(mktemp -d "${TMPDIR:-/tmp}/slang_dev.XXXXXX")
trap 'rm -rf "$work"' EXIT

# tests/ffi* link the C fixture library, as in run_tests.sh.
if ! cc -std=c11 -O2 -c tests/ffi/lib.c -o "$work/lib.o" ||
        ! ar rcs "$work/libslffi.a" "$work/lib.o"; then
    echo "FAIL ffi (fixture library failed to build)"
    exit 1
fi
LIBRARY_PATH="$work${LIBRARY_PATH:+:$LIBRARY_PATH}"
export LIBRARY_PATH
skip=" pkgpin pkgsubdir pkgtrans "

if [ -n "${DEV_TESTS:-}" ]; then
    names=$DEV_TESTS
else
    names=""
    for d in tests/*/; do
        n=$(basename "$d")
        case "$n" in (fail_*) continue ;; esac
        case "$skip" in (*" $n "*) continue ;; esac
        [ -f "$d/main.sl" ] && names="$names $n"
    done
fi

# shellcheck disable=SC2086
printf '%s\n' $names |
    xargs -P "$jobs" -I{} sh "$0" --one {} "$work" >"$work/results"

what="${flags:+$flags }builds"
[ "$flags" = --dev ] && what="dev builds"
fail=0
total=0
for n in $names; do
    total=$((total + 1))
    r=$(sed -n "s/^$n //p" "$work/results")
    [ "$r" = ok ] && continue
    fail=1
    echo "FAIL $what: $n (${r:-no result})"
    case "$r" in
        build) head -20 "$work/$n.build" | sed 's/^/  /' ;;
        output) head -20 "$work/$n.diff" | sed 's/^/  /' ;;
        *) tail -10 "$work/$n.err" "$work/$n.out" 2>/dev/null | sed 's/^/  /' ;;
    esac
done
[ "$fail" -eq 0 ] && echo "PASS $what ($total programs)"
exit "$fail"
