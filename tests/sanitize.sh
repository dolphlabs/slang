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
# Each test is built twice: as one translation unit (`--asan`), and as the
# split, cached build `--dev --asan` makes (runtime object plus program
# units), which the runtime and the units must agree on: sl_task's layout
# and the stack-switch hooks both depend on the sanitizer. The split build
# runs fewer times (SANITIZE_DEV_RUNS, default 3).
#
# Usage: tests/sanitize.sh [runs]        (default 10; SANITIZE_RUNS too)
#        SANITIZE_TESTS="a b" tests/sanitize.sh   to run only those

set -u
cd "$(dirname "$0")/.." || exit 1

runs=${1:-${SANITIZE_RUNS:-10}}
dev_runs=${SANITIZE_DEV_RUNS:-3}
tests=${SANITIZE_TESTS:-"
    rc_value_share rc_share_matrix rc_natives rc_native_args rc_borrow_held concat_chain strings_unchanged
    rc_value_elems rc_value_elems_shared gc_struct_refs
    rc_sync_objects rc_join_dropped join_many_waiters httpc_reverse_proxy httpc_proxy_change pg_shared_conn http2_unified_tls
    rc_orc_cycles rc_orc_list_held rc_traced_stores rc_orc_shared_root rc_orc_long_list rc_leak_paths rc_gc_box rc_defer_deref rc_defer_push
    rc_shared_cycle_objects rc_shared_cycle_context rc_shared_cycle_chan
    rc_shared_cycle_join rc_shared_cycle_stress rc_orc_empty_bytes
    rc_panic_unwind rc_panic_unwind_own rc_panic_unwind_tmp rc_panic_unwind_defer rc_panic_unwind_slots
    chan_recv_promoted
    spawn_call_args spawn_churn spawn_fn_values spawn_isolation
    spawn_join_local spawn_join_marking
    select select_send_escapes select_stress select_timeout
    sched_runnext sched_wakeup
    gc_stress
    json_deep_nesting
    bytes_global
    stack_grow stack_grow_hoisted stack_grow_recursion big_frame
    ffi ffi_stack ffi_args ffi_str ffi_str_null ffi_blocking ffi_blocking_hold
    ffi_struct ffi_struct_places link_source ffi_callback ffi_callback_guard ffi_sqlite ffi_export
"}

ASAN_OPTIONS="detect_stack_use_after_return=0:detect_leaks=0:abort_on_error=0:halt_on_error=1${ASAN_OPTIONS:+:$ASAN_OPTIONS}"
export ASAN_OPTIONS

# The collector of shared cycles, running nearly all the time
# (runtime/sl_scc.c): it frees objects while other tasks run.
SLANG_SHARED_CYCLES_AT=4
export SLANG_SHARED_CYCLES_AT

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
# run_leg <label> <runs> <slangc flags...>: build each test with the flags,
# run it <runs> times. Binaries keep the label in their name.
run_leg() {
    leg=$1
    leg_runs=$2
    shift 2
    for name in $tests; do
        src="tests/$name/main.sl"
        [ -f "$src" ] || { echo "SKIP $name (no tests/$name/main.sl)"; continue; }
        bin="$work/$name.$leg"
        if ! ./slangc "$src" "$@" -o "$bin" >"$bin.build" 2>&1; then
            echo "FAIL $name [$leg] (build)"
            tail -5 "$bin.build"
            fail=1
            continue
        fi
        bad=0
        i=1
        while [ "$i" -le "$leg_runs" ]; do
            "$bin" </dev/null >"$bin.out" 2>"$bin.err"
            code=$?
            if grep -q "ERROR: AddressSanitizer" "$bin.err"; then
                echo "FAIL $name [$leg] (run $i/$leg_runs: AddressSanitizer report)"
                grep -A25 "ERROR: AddressSanitizer" "$bin.err" | head -40
                bad=1
                break
            fi
            if [ -f "tests/$name/expected.txt" ] &&
                    ! diff -q "tests/$name/expected.txt" "$bin.out" >/dev/null; then
                echo "FAIL $name [$leg] (run $i/$leg_runs: output mismatch, exit $code)"
                diff "tests/$name/expected.txt" "$bin.out" | head -10
                tail -5 "$bin.err"
                bad=1
                break
            fi
            i=$((i + 1))
        done
        if [ "$bad" -eq 0 ]; then
            echo "PASS $name [$leg] ($leg_runs runs)"
        else
            fail=1
        fi
    done
}

run_leg asan "$runs" --asan
run_leg dev "$dev_runs" --asan --dev

# LeakSanitizer (Linux only: it is not available on macOS arm64). These
# tests free everything, C heap included -- a TLS client's SSL_CTX, a
# compressor's scratch buffer -- which --mem-verify cannot see, since it
# counts RC blocks only. One run each, any leak report fails.
leak_tests=${SANITIZE_LEAK_TESTS:-"
    rc_leak_paths rc_value_elems rc_sync_objects rc_orc_cycles
    nats_tls_close tls_ctx_free rc_panic_unwind_own rc_panic_unwind_defer
"}
if [ "$(uname -s)" = Linux ]; then
    for name in $leak_tests; do
        bin="$work/$name.asan"
        [ -x "$bin" ] || ./slangc "tests/$name/main.sl" --asan -o "$bin" \
            >"$bin.build" 2>&1 || {
            echo "FAIL $name (asan build for leak check)"; fail=1; continue; }
        ASAN_OPTIONS="$ASAN_OPTIONS:detect_leaks=1" "$bin" </dev/null \
            >"$bin.out" 2>"$bin.err"
        if grep -q "ERROR: LeakSanitizer" "$bin.err"; then
            echo "FAIL $name (LeakSanitizer report)"
            grep -A20 "Direct leak" "$bin.err" | head -40
            fail=1
        else
            echo "PASS $name (no leaks)"
        fi
    done
fi

tests/lib/run.sh --asan || fail=1

if [ "$fail" -ne 0 ]; then
    echo "sanitizer tests failed"
    exit 1
fi
echo "all sanitizer tests passed"
