#!/bin/sh
# The shared-cycle stress test for a set time, with the collector on, under
# a sanitizer. tests/sanitize.sh and tests/race.sh run the same test for a
# few seconds; this is for a change to runtime/sl_scc.c, or to what it
# depends on (the count word, the guards).
#
#   tests/soak.sh --asan|--race [minutes]      default 10
#
# Runs take turns at collecting on every suspect, every 20, and as a normal
# program does. Each must print 0 (no node was freed while in use) with no
# report. In CI: run the workflow by hand with "soak" set to the minutes.
set -u
cd "$(dirname "$0")/.." || exit 1
mode=${1:-}
minutes=${2:-10}
case "$mode" in
--asan) report="ERROR: AddressSanitizer" ;;
--race) report="WARNING: ThreadSanitizer" ;;
*) echo "usage: tests/soak.sh --asan|--race [minutes]"; exit 2 ;;
esac
work=$(mktemp -d "${TMPDIR:-/tmp}/slang_soak.XXXXXX")
trap 'rm -rf "$work"' EXIT
ASAN_OPTIONS="detect_stack_use_after_return=0:detect_leaks=0:halt_on_error=1"
TSAN_OPTIONS="suppressions=$(pwd)/tests/tsan.supp:halt_on_error=0:exitcode=0"
export ASAN_OPTIONS TSAN_OPTIONS
if ! ./slangc tests/rc_shared_cycle_stress/main.sl "$mode" -o "$work/stress" >"$work/build" 2>&1; then
    echo "FAIL soak (build)"; tail -5 "$work/build"; exit 1
fi
end=$(($(date +%s) + minutes * 60))
runs=0
while [ "$(date +%s)" -lt "$end" ]; do
    for at in 1 20 0; do # 0: not fixed
        SLANG_SHARED_CYCLES=1 SLANG_SHARED_CYCLES_AT=$at STRESS_ROUNDS=20000 \
            timeout 900 "$work/stress" </dev/null >"$work/out" 2>"$work/err"
        code=$?
        if [ "$code" -ne 0 ] || [ "$(cat "$work/out")" != 0 ] || grep -q "$report" "$work/err"; then
            echo "FAIL soak $mode, run $((runs + 1)), collecting at $at (exit $code)"
            head -c 200 "$work/out"
            head -60 "$work/err"
            exit 1
        fi
        runs=$((runs + 1))
    done
done
echo "PASS soak $mode: $runs runs in $minutes minutes"
