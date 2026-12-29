#!/bin/sh
# The concurrency tests under ThreadSanitizer (slangc --race), N runs each.
# A report fails the run unless tests/tsan.supp suppresses it (each entry
# there has a reason). Linux only, where the CI job runs it; the macOS runs
# were not made reliable.
#
#   tests/race.sh [runs]     RACE_TESTS="a b" to run only those
#
# stack_grow and stack_grow_recursion are left out: they recurse 1000000 and
# 200000 deep, and TSan keeps each thread's call stack in a fixed buffer of
# 65536 frames, checked only in its debug builds, so deeper recursion
# overwrites TSan's own state.
set -u
runs=${1:-3}
if [ "$(uname -s)" != Linux ]; then
    echo "SKIP race tests (ThreadSanitizer runs on Linux only)"
    exit 0
fi
tests=${RACE_TESTS:-"
    rc_value_share rc_share_matrix rc_natives rc_native_args rc_borrow_held strings_unchanged
    rc_value_elems rc_value_elems_shared
    rc_sync_objects rc_join_dropped join_many_waiters rc_orc_cycles rc_orc_list_held rc_traced_stores rc_orc_shared_root rc_leak_paths rc_panic_unwind rc_panic_unwind_slots
    rc_shared_cycle_objects rc_shared_cycle_context rc_shared_cycle_chan
    rc_shared_cycle_join rc_shared_cycle_stress
    httpc_reverse_proxy httpc_proxy_change pg_shared_conn http2_unified_tls tls_ctx_free
    chan_recv_promoted
    spawn_call_args spawn_churn spawn_fn_values spawn_isolation
    spawn_join_local spawn_join_marking
    select select_send_escapes select_stress select_timeout
    sched_runnext sched_wakeup
    gc_stress json_deep_nesting bytes_global
    stack_grow_hoisted big_frame
    ffi_blocking ffi_struct ffi_callback ffi_export
"}
work=$(mktemp -d "${TMPDIR:-/tmp}/slang_race.XXXXXX")
trap 'rm -rf "$work"' EXIT
TSAN_OPTIONS="suppressions=$(pwd)/tests/tsan.supp:halt_on_error=0:exitcode=0${TSAN_OPTIONS:+:$TSAN_OPTIONS}"
export TSAN_OPTIONS

# The collector of shared cycles, running nearly all the time
# (runtime/sl_scc.c): it reads objects while other tasks change them.
SLANG_SHARED_CYCLES_AT=4
export SLANG_SHARED_CYCLES_AT

# tests/ffi* link the C fixture library, as in run_tests.sh.
if ! cc -std=c11 -O2 -c tests/ffi/lib.c -o "$work/lib.o" ||
        ! ar rcs "$work/libslffi.a" "$work/lib.o"; then
    echo "FAIL ffi (fixture library failed to build)"
    exit 1
fi
LIBRARY_PATH="$work${LIBRARY_PATH:+:$LIBRARY_PATH}"
export LIBRARY_PATH

fail=0
for name in $tests; do
    bin="$work/$name"
    if ! ./slangc "tests/$name/main.sl" --race -o "$bin" >"$work/$name.build" 2>&1; then
        echo "FAIL $name (race build)"; tail -5 "$work/$name.build"; fail=1; continue
    fi
    bad=0
    i=1
    while [ "$i" -le "$runs" ]; do
        timeout 300 "$bin" </dev/null >"$work/$name.out" 2>"$work/$name.err"
        if grep -q "WARNING: ThreadSanitizer" "$work/$name.err"; then
            echo "FAIL $name (run $i/$runs: ThreadSanitizer report)"
            grep -A30 "WARNING: ThreadSanitizer" "$work/$name.err" | head -40
            bad=1; break
        fi
        if [ -f "tests/$name/expected.txt" ] &&
                ! diff -q "tests/$name/expected.txt" "$work/$name.out" >/dev/null; then
            echo "FAIL $name (run $i/$runs: output mismatch)"
            diff "tests/$name/expected.txt" "$work/$name.out" | head -10
            bad=1; break
        fi
        i=$((i + 1))
    done
    if [ "$bad" -eq 0 ]; then echo "PASS $name ($runs runs)"; else fail=1; fi
done
tests/lib/run.sh --race || fail=1
if [ "$fail" -ne 0 ]; then echo "race tests failed"; exit 1; fi
echo "all race tests passed"
