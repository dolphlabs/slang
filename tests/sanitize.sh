#!/bin/sh
# Concurrency tests under AddressSanitizer, each run several times.
#
# The RC memory system's worst bugs are races: a value reaches another task
# still on non-atomic counts, a count is lost, and the block is freed while
# in use. In a normal build that shows up as a crash in roughly one run in
# five, far from the cause, in a later sl_rc_alloc. `slangc --asan` turns
# off the RC allocator's block caches, so every free is a real free() and
# ASan reports the use-after-free or double free at the access.
#
# The runtime tells ASan about every green-task stack switch (SL_ASAN_* in
# runtime/sl_core.c), so stack accesses are checked against the right
# stack. Fake stacks are not tracked across switches, so
# detect_stack_use_after_return stays off. A failure is an
# "ERROR: AddressSanitizer" report or wrong output.
#
# Usage: tests/sanitize.sh [runs]        (default 10; SANITIZE_RUNS too)
#        SANITIZE_TESTS="a b" tests/sanitize.sh   to run only those

set -u
cd "$(dirname "$0")/.." || exit 1

runs=${1:-${SANITIZE_RUNS:-10}}
tests=${SANITIZE_TESTS:-"
    rc_value_share rc_share_matrix rc_value_elems rc_value_elems_shared
    rc_sync_objects rc_join_dropped httpc_reverse_proxy http2_unified_tls
    rc_orc_cycles rc_leak_paths
    chan_recv_promoted
    spawn_call_args spawn_churn spawn_fn_values spawn_isolation
    spawn_join_local spawn_join_marking
    select select_send_escapes select_stress select_timeout
    sched_runnext sched_wakeup
    gc_stress
    json_deep_nesting
    bytes_global
    stack_grow stack_grow_hoisted big_frame
    ffi ffi_stack
"}

ASAN_OPTIONS="detect_stack_use_after_return=0:detect_leaks=0:abort_on_error=0:halt_on_error=1${ASAN_OPTIONS:+:$ASAN_OPTIONS}"
export ASAN_OPTIONS

work=$(mktemp -d /tmp/sl_sanitize.XXXXXX)
trap 'rm -rf "$work"' EXIT

# tests/ffi* link the C fixture library, as in run_tests.sh. ffi_stack runs
# deep C recursion on the worker's native stack (sl_rt_call_on_stack),
# the one switch ASan is told about from inside a task.
if ! cc -std=c11 -O2 -c tests/ffi/lib.c -o "$work/lib.o" ||
        ! ar rcs "$work/libslffi.a" "$work/lib.o"; then
    echo "FAIL ffi (fixture library failed to build)"
    exit 1
fi
LIBRARY_PATH="$work${LIBRARY_PATH:+:$LIBRARY_PATH}"
export LIBRARY_PATH

fail=0
for name in $tests; do
    src="tests/$name/main.sl"
    [ -f "$src" ] || { echo "SKIP $name (no tests/$name/main.sl)"; continue; }
    bin="$work/$name"
    if ! ./slangc "$src" --asan -o "$bin" >"$work/$name.build" 2>&1; then
        echo "FAIL $name (asan build)"
        tail -5 "$work/$name.build"
        fail=1
        continue
    fi
    bad=0
    i=1
    while [ "$i" -le "$runs" ]; do
        "$bin" </dev/null >"$work/$name.out" 2>"$work/$name.err"
        code=$?
        if grep -q "ERROR: AddressSanitizer" "$work/$name.err"; then
            echo "FAIL $name (run $i/$runs: AddressSanitizer report)"
            grep -A25 "ERROR: AddressSanitizer" "$work/$name.err" | head -40
            bad=1
            break
        fi
        if [ -f "tests/$name/expected.txt" ] &&
                ! diff -q "tests/$name/expected.txt" "$work/$name.out" >/dev/null; then
            echo "FAIL $name (run $i/$runs: output mismatch, exit $code)"
            diff "tests/$name/expected.txt" "$work/$name.out" | head -10
            tail -5 "$work/$name.err"
            bad=1
            break
        fi
        i=$((i + 1))
    done
    if [ "$bad" -eq 0 ]; then
        echo "PASS $name ($runs runs)"
    else
        fail=1
    fi
done

# LeakSanitizer (Linux only: it is not available on macOS arm64). These
# tests free everything, C heap included -- a TLS client's SSL_CTX, a
# compressor's scratch buffer -- which --mem-verify cannot see, since it
# counts RC blocks only. One run each, any leak report fails.
leak_tests=${SANITIZE_LEAK_TESTS:-"
    rc_leak_paths rc_value_elems rc_sync_objects rc_orc_cycles
    nats_tls_close tls_ctx_free
"}
if [ "$(uname -s)" = Linux ]; then
    for name in $leak_tests; do
        bin="$work/$name"
        [ -x "$bin" ] || ./slangc "tests/$name/main.sl" --asan -o "$bin" \
            >"$work/$name.build" 2>&1 || {
            echo "FAIL $name (asan build for leak check)"; fail=1; continue; }
        ASAN_OPTIONS="$ASAN_OPTIONS:detect_leaks=1" "$bin" </dev/null \
            >"$work/$name.out" 2>"$work/$name.err"
        if grep -q "ERROR: LeakSanitizer" "$work/$name.err"; then
            echo "FAIL $name (LeakSanitizer report)"
            grep -A20 "Direct leak" "$work/$name.err" | head -40
            fail=1
        else
            echo "PASS $name (no leaks)"
        fi
    done
fi

if [ "$fail" -ne 0 ]; then
    echo "sanitizer tests failed"
    exit 1
fi
echo "all sanitizer tests passed"
