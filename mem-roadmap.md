# memory system roadmap

Hardening plan for the tri-tier (no-GC) memory system, written `2026-12-17`
after the CI failures that followed the move from the tracing GC.

Each item says what is wrong, what to do, and when it counts as done. They
are ordered so that early phases make later ones cheaper and safer: first
catch the bugs, then remove the class of bug, then fix the remaining design
gaps, then clean up. Tick items off as they land.

## Phase 0 — Stop the leaks (found while working on item 4)

Running every test under `--mem-verify` (zero live RC blocks at exit) on
2026-12-17 found **219 of 318 tests leaking**, the worst holding 96 MB at
exit. This outranks everything below: on a server, every request leaks.

- [ ] **0. Temporaries and container ownership.** Progress: 219 → 159 →
  109 → 82 → 46 leaking tests of 320 (5 more need fixtures). What remains
  is on `tests/leaks_allow.txt` with a reason: tasks or servers still
  running at exit, deliberate panics, and the gaps listed below.
  - [x] A fresh RC value that is only read is released after the read:
        comparison operands, `print`/`println` arguments, discarded
        results (`f();`), arguments of builtins that only read them
        (`len`, `to_int`, `to_float`, `to_bytes`, `has`, `del`, `inspect`,
        `err_of`, …), and the base of `f().x` / `f()[i]` / `f()[a..b]`
        (`rc_is_tmp` / `rc_tmp_release` in `move.c`, `gen_read_of_tmp` and
        `builtin_borrows_arg` in `expr.c`).
  - [x] Use-after-free: `let b = to_str(a)` and `let e = err_of(r)` took no
        reference and released one at scope end. Both results are now
        retained.
  - [x] `push(xs, v)` returns `xs`, not a fresh value.
  - [x] `print` of a `bytes` value no longer evaluates its expression twice.
  - [x] `a[i] = v` releases the element it overwrites.
  - [x] `m[k] = v` on an existing key releases the old value and the
        incoming key the map does not keep (`sl_map_put`). Checked with
        duplicate keys through both `json.decode` paths under ASan.
  - [x] Lists and maps of RC *values* (`[opt[T]]`, `map[str]Pair`)
        release, retain and share their elements. Element kinds from
        `SL_ELEM_VAL` (16) up index the program's `sl_elem_ops` table
        (drop/share/retain per type, emitted before `main()` by
        `emit_elem_ops_table`, registered with `sl_rc_register_elem_ops`);
        `sl_slot_op` in `sl_containers.c` is the one place a container acts
        on a slot. Tests: `rc_value_elems` (under `--mem-verify`),
        `rc_value_elems_shared` (under ASan).
  - [x] A map that had seen a `del` walked `order[0..count)` on drop and
        share, though deletes leave `-1` gaps up to `olen`: it read the
        word before the keys buffer as an entry and missed the last ones,
        which leaked and were not shared with the map. `del` now releases
        the entry it removes.
  - [x] Lists built by the runtime (`split`, `os.environ`, `os.list_dir`,
        `proc.args`, DNS answers, query keys, x509 names, UDP pairs) and
        maps built by `json.decode` used kind 1, which nothing released.
  - [x] Temporary operands of list `+` and `bytes` `+`, and a temporary map
        key (`m["p" + to_str(i)]`), are released.
  - [x] Spawned tasks release their arguments after the call: the spawn
        site took a reference for the task and nothing dropped it, so every
        `spawn` leaked what it was passed.
  - [x] Memory safety: `push(js, spawn worker(h))` left `h` on the stack
        (escape analysis only marked spawn *statements*' arguments). Sharing
        and retaining it wrote into the neighbouring stack slot, and the
        workers read the parent's frame.
  - [x] `chan`, `mutex` and `join` are RC-managed types (`SL_TID_CHAN`,
        `SL_TID_MUTEX`, `SL_TID_JOIN`), born shared. A channel's drop
        releases its queued values; a join owns its task's result and
        error, and `join_wait` / `join_err` hand out references of their
        own (a second `join_wait` used to read a freed value once anything
        released the first). A spawned task holds a reference to its join
        until it has finished it (spawn site retains; trampoline or
        `sl_rt_fail` releases), so dropping the handle early is safe.
        Tests: `rc_sync_objects` (`--mem-verify`), `rc_join_dropped` (ASan).
  - [x] `sl_join_fail` called libc `free()` on an RC string.
  - [x] A failed `guard let` / `if let` on a fresh result released nothing:
        its error leaked, and an `else let e = err_of(..)` binding was a
        copy nothing dropped.
  - [x] `break` / `continue` dropped only the innermost block's locals,
        not the loop body's: `let p = m[k]; if c { continue; }` leaked `p`.
  - [x] Third batch (sweep follow-up):
        - method calls release a temporary receiver and temporary arguments
          (`mk(1).total(mk(2))`; `method_recv_gc` leaked 84,000 blocks);
        - decoders allocate gc structs with their type id
          (`gc_struct_alloc_expr`): a raw block's drop never ran, so every
          `json.decode`d or pg-row struct leaked its fields;
        - `sl_gc_realloc` frees the block it outgrew (json/inspect
          builders);
        - the json fallback tree is freed (`sl_json_tree_free`), also on a
          parse error, and decoders release what they built when the
          input is rejected part-way; `sl_json_wrap_err` releases the
          message it wraps (2 MB for one 511-deep error);
        - `push` is as fresh as its list (a discarded `push([..], v)`);
        - `join_wait`, `chan_recv`, `chan_close`, `mutex_lock/unlock`
          borrow their argument (`join_wait(spawn f())`);
        - `select`: an arm that did not fire releases its send value; a
          receive arm's binding owns the value;
        - tagged enums with RC payloads are RC values (switch on the tag);
          `switch` owns a fresh scrutinee, and a switch expression is fresh
          (its arms take references);
        - zstd/brotli/lz4 free their scratch buffers (`SL_Z_DROP`).
  - [x] A panic drops what the frames it leaves own (decided 2026-12-19:
        unwind and drop). A slang function with owned RC locals keeps an
        `sl_uw_frame` on its stack, linked from the task when it registers
        its first local (`uw_register`); scope ends lower its count before
        dropping, returns unlink it, and `sl_rt_fail` walks the chain
        (`sl_uw_unwind`) down to the protected call or the task's start.
        Spawn trampolines register the task's arguments; a temporary panic
        message is released (`sl_rt_panic_tmp`). A stack list nothing can
        grow stays out of the frame (`may_grow`, escape.c), since it never
        spills -- registering it forced it to memory (a recursive test's
        frame went from 16 to 240 bytes and overflowed). Cost: about 3-7%
        on a loop calling a function with two owned strings, 4% with owned
        values. Test: `rc_panic_unwind` (12133 blocks live before, 0
        after); the leak allowlist is empty.
  - [x] The rest of the panic path (2026-12-21):
        - `own` boxes, arenas and links: each drop-flagged type gets a
          generated drop the slot names (`SL_UW_DROP_BASE`); a moved box's
          slot is cleared. Test `rc_panic_unwind_own` (1300 -> 0).
        - temporaries mid-expression (call arguments and receivers,
          builtin arguments, map keys, switch scrutinees) hold a slot while
          held (`uw_tmp_open`/`uw_tmp_close`). About 0.5% on a call-heavy
          loop. Test `rc_panic_unwind_tmp` (1099 -> 0).
        - deferred calls run on a panic, as in Go: a function's defer state
          is one struct at slot 0 (`SL_UW_DEFER`) whose first word is its
          runner (`sl_dfr_<fn>`); the unwinder runs a frame's defers before
          dropping its locals, with preemption on. A defer is marked called
          (2) before its call, so a panicking defer lets the others run and
          only has its arguments released. The joiner is woken after the
          defers, and the latest panic's message wins. The main task runs
          its defers before exiting. About 1.6 ns per call to a function
          that arms a defer (the task lookup linking its frame). Test
          `rc_panic_unwind_defer` (1500 -> 0).
  - Values held by top-level globals at exit are not a leak; `--mem-verify`
    counts them.
  - [x] `--mem-verify` builds wait up to 2 s at the end of main for
        spawned tasks to finish (`sl_rt_verify_wait`), so the count no
        longer depends on scheduling; still-running tasks are reported
        BUSY, not judged.
  - [x] Every test under `--mem-verify`: `tests/leaks.sh`, CI job
        `leaks (linux-x86_64)`. A leak fails unless the test is on
        `tests/leaks_allow.txt` with its reason; a listed test that comes
        back clean is reported for removal. Not in `make test`: it builds
        every test a second time. (Top-level `let`s are released at the end
        of `main`; package globals hold only literals.)
  - [x] TLS contexts: `net.tls_ctx_free`; httpc, nats, smtp and websocket
        free the context they make for a connection. mysql, pg and redis
        cache one on a shared `Config`, which lives as long as the `Config`
        -- a destructor hook for `rawptr` fields would free it with it.
  - [x] `gc T` boxes (`let g: gc Rec = ..`) are reference counted
        (`type_is_rc_managed`). A heap box is an RC block of T's type id,
        whose type-table row now drops and shares T's fields (value structs
        got NULL there before); a box that does not escape stays on the
        stack, with an `SL_HDR_ARENA` header and its fields dropped at scope
        exit; a struct field of type `gc T` is released with the struct.
        A box holding a box of its own type can make a cycle, which ORC
        does not see (value structs have no visit function). Tests:
        `rc_gc_box` (`--mem-verify`, ASan), `escape_roots`,
        `gc_nested_literal`.
  - [x] `defer_gc_remediation` was thought to leak a local a `defer`
        borrows; the locals are dropped after the defers run. The leaks
        were two other things: a deferred call's result was discarded
        unreleased (`defer f(&b)` with f returning a str), and a store
        through a `&mut`, `own` or `gc` pointer (`*r = *r + x`) never
        released the value it overwrote. Test: `rc_defer_deref`.
  - [x] The unexplained allowlist entries (`redis` ~830 blocks, the
        network and TLS tests, `value_opts`, `json_deep_nesting`), traced
        with `SLANG_MEM_TRACE=1` (a `--mem-verify` build lists every live
        block: type, size, first bytes, allocation backtrace):
        - ORC root buffers were per thread; a block released to 0 while
          buffered waited for that thread's next collection (256 roots).
          They are per task now (`sl_task.orc`), collected as the task
          finishes (`sl_orc_task_done`). Per-thread buffers were also a
          memory-safety bug: a task that moved left its roots behind, and
          the worker it left ran trial deletion over objects the task was
          still using (ThreadSanitizer, `httpc_reverse_proxy`).
        - A shared object is never in a root buffer: sharing it takes it
          out (`sl_mark_shared_deep`, `sl_orc_forget_root`), so no
          collection reads a header another task's atomic counts move.
          Test: `rc_orc_shared_root`.
        - `link.send_bytes` and `json.encode` released no temporary
          argument; pg bytes cells decoded for the JSON path leaked; TLS
          and dial errors were copied from a message nothing freed.
        The allowlist now holds only the tests that panic on purpose.
  - **Done when:** the allowlist holds only tests whose live blocks are
    explained by work still running at exit.

## Phase 1 — Catch races before users do

Most of the bugs fixed so far only crashed about one run in five under real
load. Until CI can find them on the first run, each fix below is verified by
luck.

- [ ] **1. Sanitizer CI job for the RC runtime.** *(from finding 11)*
  - [x] `slangc --asan` (also `SLANG_ASAN=1`): AddressSanitizer with
        `SL_RC_NO_TCACHE`, which sends every RC block straight to
        `malloc`/`free`.
  - [x] ASan is told about every green-task stack switch
        (`SL_ASAN_*` in `sl_core.c`, the grower switches in `sl_sched.c`,
        `sl_rt_call_on_native`), and a recycled task stack is unpoisoned
        (`sl_stack_unpoison`). Before this, recycled stacks and inline
        joins gave false reports.
  - [x] `tests/sanitize.sh [runs]`: 23 concurrency, stack-growth and FFI
        tests under `--asan`, each run N times; CI job `sanitize
        (linux-x86_64)` runs it 20 times each.
  - [x] Run it in `--dev` builds too. `--dev --asan` keeps the split,
        cached build: the runtime object and the units are compiled at
        `-O0` with ASan and `SL_RC_NO_TCACHE` (`DEV_ASAN_CFLAGS` in
        `src/main.c`), keyed apart from plain `--dev` objects. The units now
        see the sanitizer switches (`SL_TSAN`/`SL_ASAN`) and the real
        `SL_ASAN_*` stack-switch hooks through the common header; before,
        they saw `sl_task` without its ASan fields (the layout check in
        `main()` caught it) and no-op switch hooks. `tests/sanitize.sh`
        runs every test in both builds (`SANITIZE_DEV_RUNS`, default 3).
  - [x] ThreadSanitizer leg: `tests/race.sh`, CI job `race (linux-x86_64)`.
        Race builds skip the allocator's thread cache (`SL_RC_NO_TCACHE`)
        and its per-thread internals are not instrumented (`SL_NO_TSAN`):
        TSan models each task as a fiber, so per-worker state looked shared.
        Fixed on the way: the netpoll hooks are atomics (set after the
        workers start); the panic path's lazily set statics. The three
        suppressions `tests/tsan.supp` held (a task reading its worker's
        thread-locals, `sl_reactor_wait_epoch`, `sl_runq_ready_to`) were
        one fiber artifact: tasks were switched in without
        synchronisation, so the worker's own writes looked unordered with
        the task. Switching in now synchronises (switching out still does
        not, so tasks get no order from sharing a worker); the file is
        empty and race.sh passed 10 runs of every test.
        `stack_grow_hoisted`, which hung under TSan on every run (5/5 on
        main), runs in race.sh again: with only the synchronising switch
        applied to main it stopped hanging (0/5; 20/20 clean on this
        branch).
  - [x] **Done check:** with the three RC-value share barriers removed,
        `tests/sanitize.sh` reports a heap-use-after-free in
        `rc_value_share` (run 4 of 20), and the plain build fails 8/20.

- [x] **2. A test for every way a value crosses tasks.**
  - [x] List every site that can publish a value to another task: the
        docstring of `tests/rc_share_matrix/gen.py`.
  - [x] For each site, test each value kind. `tests/rc_share_matrix`
        (generated, with its expected output): 13 kinds (now also `bytes`,
        tagged enums, `gc T` boxes, a str a native handed back, and the
        package globals) x 17 stores and 4 hand-overs, with readers and
        consumers racing the producers. In the sanitizer and race jobs and
        the `--dev` list. Each site stores a value of its own: storing one
        value through all of them tested only the first, which shared it.
  - [x] Globals: package globals hold only literals and cannot be
        reassigned, so nothing is published by storing in one; their static
        values go through every site above.
  - [x] Natives that store their arguments: none keeps a slang value past
        its call, each copies what it needs later.
        `tests/rc_native_args` holds them to it (bound SQL parameters, TLS
        contexts, patterns, watches, the environment, parked calls). The
        environment is now behind a runtime lock (`sl_env_lock`): libc
        does not allow `getenv` in one thread during `setenv` in another.
  - [x] Fixed on the way, each a use-after-free on every ASan run: a store
        into a shared object that was not a direct field of a gc struct did
        not share the value. That is `h.p.s = v` with `p` a value struct,
        a field of a `gc T` box, and any store through a `&mut` into a
        shared object (`f(&mut h.p)`, `h.p.set(v)`). `rc_slot_share`
        (move.c) now finds the block a slot lives in; a `&mut`'s owner is
        unknown, so its store shares unless the slot is on the running
        task's own stack (`sl_rc_slot_is_local`).
  - [x] **Done check:** with the store barriers removed, each of the 17
        stores alone fails 3 of 3 runs under `--asan`.

## Phase 2 — Remove the bug class

- [ ] **3. One store helper for all heap writes.** *(finding 3)*
  Today each store site (`stmt.c` field and index stores, map stores,
  `expr.c` `push`, `spawn`, `chan_send`, `select`) writes its own
  retain/share/release code, with separate branches for RC pointers and RC
  values. A missing branch compiles fine and shows up later as a rare
  use-after-free; three such gaps were found on 2026-12-17.
  - [x] `rc_store_retain`, `rc_store_share`, `rc_publish` and
        `rc_store_release_old` in `move.c`, each covering RC pointers and
        RC values.
  - [x] Field, index and map stores, `push`, `chan_send`, `select` send
        arms and both spawn paths use them; the inline copies are gone.
  - [x] `run_tests.sh` (heap store barriers) fails if the share barrier is
        emitted outside `move.c`.
  - **Done when:** adding a new RC type category means changing only the
    helpers, and the phase 1 matrix passes.

- [x] **4. Ownership from the function signature, not the expression's
  shape.** *(finding 4)*
  `expr_is_rc_fresh` treats any call, any literal and any `+` as returning
  a value the caller owns. Natives that return one of their arguments, or a
  cached value, break that assumption; the `??` ownership fix, the string
  fast-path retains and the enum constructor retain were all this bug.
  - Finding: natives already follow one rule at runtime (a result is always
    owned; one that returns its input retains it first), so a second
    source of truth in the signatures is not needed. Builtins did not
    follow it: see phase 0 (`to_str`, `err_of`, `push`).
  - [x] A generated test calling every pure native (strings, encoding,
        unicode, math, compress, crypto, regex) with fixture arguments,
        including the inputs that take the "returns its input" fast paths,
        under `--mem-verify` and `--asan`: `tests/rc_natives`. It reads the
        signature tables, and `run_tests.sh` fails if a native was added
        without it. Dropping the reference in any of the 8 fast paths fails
        it.
  - **Done when:** that test is clean, and phase 0's `--mem-verify` sweep
    is.

- [x] **4a. A borrowed value is held while other code runs.**
  Reading a field, an element or a `*r` takes no reference: the value lives
  as long as the place keeps it. Nothing covered code that ran before the
  last use and stored there: in `f(h, h.name)` a body of `f` that assigns
  `h.name` freed its own second parameter. Of 197 forms tried, 120 were a
  use-after-free (arguments, receivers, `&h.v`, both sides of `+`, `==` and
  `<`, native and builtin arguments, index, slice and store bases, map keys,
  list and struct literals, a `select` arm's channel, a loop's container and element, a `switch`'s
  bindings).
  - [x] `src/codegen/hold.c` marks such a read to take a reference; it then
        counts as fresh, so the release after a temporary's last use, and
        the panic unwinding, apply to it as they are.
  - [x] Taken only where needed: `compute_quiet_fns` finds, by name, the
        functions that cannot drop a reference their caller borrowed. A call
        to one costs what it did. A call that may store costs one retain and
        release for each borrowed argument (about 4 ns), a loop whose body
        may, one per element.
  - [x] The other direction: a by-value parameter, loop variable or `switch`
        binding changed in place (`v.s = x`, `f(&mut x)`) released the
        reference of whatever it was read from. It takes its own when bound.
  - [x] **Done check:** `tests/rc_borrow_held` has every form, in the
        sanitizer, race and `--dev` lists.
  - Not covered: two tasks using one object with no synchronisation, which
    is a data race in the program.

## Phase 3 — Design gaps

- [x] **5. Collect cycles among shared objects.** *(finding 5)*
  ORC skipped any object marked shared (`sl_orc.c`, the
  `SL_HDR_ARENA | SL_HDR_SHARED` early returns), so a cycle between objects
  that have crossed threads was never freed. Design:
  [shared-cycles-design.md](shared-cycles-design.md) (accepted).
  - [x] First measure. The pool, given here before as the example, does not
        leak: 0 blocks left after 104,000 rounds. A `context.with_cancel`
        handed to a task and never cancelled does: 9 blocks each.
  - [x] Agree on the approach: a concurrent collector that never pauses the
        program, and that follows channel queues and `join` results. The
        fallback is a stop-the-world scan.
  - [x] Implement it (`runtime/sl_scc.c`), on by default;
        `SLANG_SHARED_CYCLES=0` turns it off.
  - **Done when:** the design's own "done when" list holds.

- [x] **6. Cheaper, bounded sharing.** *(finding 6)*
  - [x] Measure what the first `spawn`/`chan_send` of a large graph costs
        in `sl_mark_shared_deep`: `bench/share`, 1M objects, Apple M1 Pro,
        ns per object (a Linux arm64 container is close).

        | value | build | first send | first send, in all |
        |---|---:|---:|---:|
        | `[int]` | 4 | 0 | nothing to walk |
        | `[str]` | 125 | 4 | 5 ms |
        | `[Item]` | 25 | 6 | 6 ms |
        | peers, linked both ways | 39 | 7 | 7 ms |
        | binary tree | 26 | 8 | 8 ms |
        | `map[str]Item` | 411 | 53 | 53 ms |

        A value the size of an HTTP request (a separate run) costs 3,240 ns to build and
        125 ns to send.
  - [x] Stop the walk at children that are already shared: it does, for
        every type, as each object returns early on its own flag. Sending
        any of the values above again takes under 1 us in all.
  - [x] Look at moving instead of sharing: not worth it. A count of 1 on
        the root says nothing about what it reaches, so proving that nobody
        else holds any of it takes the same walk.
  - [x] Find the paths that are not covered. No C native keeps a slang
        value past its call (item 2). Of the runtime's own, `c.hold` shares
        what it keeps, and the rest return fresh values. `join` did not
        share its result or its panic message, so several tasks reading one
        used it after free: `sl_join_finish`, `sl_join_fail` and
        `sl_share_join` now do (`tests/join_many_waiters`).
  - **Done when:** every native that keeps an argument has a test in the
    phase 1 matrix. (This also asked for an O(1) first send of a fresh
    1M-element list. `[int]` has one; the others cost 5 to 53 ms, once, a
    fraction of building them.)

- [ ] **7. Allocator cache that survives task migration.** *(finding 7)*
  The per-thread RC cache is reached through `noinline` functions and
  `asm volatile` barriers that stop the compiler from reusing a thread-local
  address after a task has moved threads. LTO or a compiler upgrade can
  undo that.
  - Finding: every cache access is already inside `SL_RC_PREEMPT_DISABLE`
    and goes through a `noinline` accessor with an `asm volatile` memory
    clobber, which no compiler may merge or hoist, LTO included. The real
    risk is a new bare `_Thread_local` read in task code.
  - [x] `tests/tls_lint.py` (run by `run_tests.sh`): fails on any direct
        `_Thread_local` use not in the reviewed list
        `tests/tls_raw_uses.txt` (23 uses today, all native-stack code or
        accessors).
  - [ ] Annotate the per-worker cache for TSan (acquire/release on switch,
        or move it onto the worker), so the TSan leg in item 1 can run.
  - [x] Add a CI build with `-flto` and with the newest GCC and Clang: the
        `newest` job runs every program with each, normally and with
        `-flto`. GCC 16.2 and Clang 22 passed, but for `include` and
        `link "./file.c"` under `-flto`, both fixed.

- [x] **8. Cheaper string retain/release.** *(finding 8)*
  Every `str` retain/release did a three-level page-bitmap lookup and a
  magic-number check to tell heap strings from literals.
  - [x] Measure the cost, by doing the check twice and comparing (Apple
        Silicon): under 2% of a small JSON decode and encode, 6% of a word
        count into a map, but about half of sorting a `list[str]` with swaps.
  - [x] Replace it. A `str` is a literal or a block of `sl_rc_alloc`; text
        from C is copied on the way in. So the check is now "is the pointer
        outside this program's own image?", two compares with addresses the
        linker supplies (`sl_str_is_rc` in `runtime/sl_rc.c`). Headers on
        literals were not needed.
  - [x] Keep the old check as a cross-check: a `--mem-verify` build does both
        and aborts if they differ, and `tests/leaks.sh` fails on that. The
        old check ignored a `str` that was already freed; this one does not,
        so such a bug has to be caught there.
  - **Result:** sorting strings 19% faster, passing them through a function
    30% (Linux) to 40% (Mac), JSON 0.4% (Mac) to 9% (Linux), the HTTP server
    unchanged.

## Phase 4 — One build model, no GC leftovers

- [x] **9. `--dev` builds generated from the same declarations.**
  *(finding 9)*
  User units get their declarations by scraping marked regions of the
  runtime source as text. Two bugs on 2026-12-17 came from this: the
  `sl_task` layout mismatch and `sl_hdr_of` not being visible.
  - [x] Move runtime types, macros and `SL_API` prototypes into real
        headers (`sl_core.h`, `sl_rc.h`, …), one beside each runtime file
        that exports anything, used by both the single-file build and the
        split build.
  - [x] Delete `extract_dev_decls` and the `SL_DEV_DECL_BEGIN`/`END`
        markers. The scraped declarations and the headers were compared over
        25 programs that between them import every native package. The one
        difference: the scraper had been running past a marker with text
        after it, and handing out four declarations nothing used.
  - [x] `tests/headers.sh` fails when a runtime function is exported but in
        no header, which would break only `--dev`, and only the programs
        that call it.
  - [x] `main()` compares the layouts the runtime was compiled with
        (`sl_rt_layout`: `sl_task` size and key offsets, `sl_arr`, `sl_map`,
        `sl_bytes`) against its own and aborts with a message on a mismatch.
        Checked: with the `--dev` mem-mode defines removed again, the
        program stops at start instead of corrupting memory.
  - [x] Run the whole `tests/*/main.sl` set in `--dev` mode in CI, not
        just the 12 in the list: `tests/dev.sh`, part of `make test`. All
        368 programs passed the first time on macOS. On Linux one did not,
        `math`, for a bug of its own: glibc's `cbrt` is inexact, and the
        optimized build computed the test's constant itself.
        Repeating the run found `quic_transport` timing out now and then,
        in either build: a lost wakeup in `sl_quic.c`.
  - **Done when:** every test passes in `--dev`, and the scraper is gone.

- [x] **10. Remove the GC leftovers.** *(finding 10)*
  - [x] `--mem=gc` and `SLANG_MEM=gc` are a clear error (gc mode emitted no
        reference counting, so it freed nothing). Nothing in zokor,
        zokor_cli, say or packages used them.
  - [x] Remove the `SL_MEM_MODE_GC` branches in codegen (~100 checks, the
        mode API, the GC root brackets in `wrap_safepoint` and
        `emit_backedge_enter`). The emitted C of every test is
        byte-identical before and after.
  - [x] Remove the dummy GC stats in `sl_tritier_compat.c`, and the GC
        rooting machinery codegen still computes but no longer emits
        (liveness root lists, ambient roots, `has_bp` unwinding)
        (`b6363823`, `3c8137ea`, `84fc2ec9`). `runtime.Stats` keeps its
        `gc_*` fields, which read 0, so programs that use them still build.
  - [x] Rename `sl_gc_alloc*` to `sl_rc_*`/`sl_alloc*` (`70836fab`). No
        aliases: nothing in zokor, zokor_cli, say or packages called the old
        names.
  - [x] `gc struct` keeps its name (decided 2026-12-19): the README says
        why -- it marks a heap value shared by reference, which has not
        changed; what manages that heap is now reference counting.
  - [x] Remove the GC-era text from the docs (`docs/internals`,
        `docs/limitations`).
  - [x] `tests/live/pg_alloc_budget` counted allocations with
        `SLANG_GC_STAT`, which no longer exists, so it always passed. It
        reads the `--mem-verify` count now, and fails without one.
  - [x] The other six allocation budgets run again, in
        `tests/alloc_budgets.sh` (called by `run_tests.sh`), on the count
        `SLANG_MEM_STAT=1` prints in a `--mem-verify` build.
  - [x] Remove what was left in the tests and templates: the comments of
        about twenty-five tests and `run_tests.sh`, and the issue and PR
        templates, described the removed collector and its settings.
  - **Done when:** `grep -ri "tracing gc\|SL_MEM_MODE_GC" src runtime` finds
    nothing outside the changelog.

## Already fixed

- [x] `opt`/value field stores into shared gc structs are shared
      (`78a31b12`).
- [x] `--dev` user units see the same memory-mode macros as the runtime
      (`78a31b12`).
- [x] Package `bytes` globals have an immortal RC header (`78a31b12`).
- [x] Concat does not release string literals (`78a31b12`).
- [x] `push` of an `opt`/value into a shared list is shared, and
      `m[k] = v` of an `opt`/value builds in `--dev`
      (`tests/rc_value_share`).
