#if defined(__linux__)
#include <sched.h>
#endif
#if defined(__APPLE__)
#include <mach-o/getsect.h> /* getsectiondata: sl_preempt_text_range_init */
#include <mach-o/ldsyms.h>  /* _mh_execute_header */
#endif
/* Tier 11: run queue + worker pool. The registry fix (top_ptr ->
 * task_slot double indirection) this design depends on for
 * correctness under worker reuse is a separate change to
 * sl_gc_thread/sl_gc_collect (runtime_gc.c); see that file's own
 * comments. */

/* sl_runq and sl_global_runq are defined earlier, in RUNTIME[]
 * (runtime_core.c) -- sl_gc_collect needs the complete type and the
 * variable itself at its own definition site, well before this file
 * is emitted. See the comment there for the full reasoning;
 * everything below just uses them, it doesn't redefine them. One
 * global queue (not a per-caller parameter) matches the plan's own
 * design and the validated spike exactly. sl_global_runq is statically
 * initialized there (PTHREAD_MUTEX_INITIALIZER/PTHREAD_COND_INITIALIZER,
 * matching sl_gc_mu's own style) -- no separate init call needed. */

/* The push itself, with NO preempt bracket of its own -- see
 * sl_runq_push just below for who gets the bracket and who must not.
 * The dangerous instant is pthread_mutex_unlock: the moment it runs, t
 * is dequeue-able by any idle worker, so t may already be running (and,
 * if it finishes, already free()d) before this function returns.
 * Nothing here touches t after the unlock, deliberately. */
static void sl_runq_push_raw(sl_runq *q, sl_task *t) {
    pthread_mutex_lock(&q->mu);
    t->next = NULL;
    if (q->tail) q->tail->next = t; else q->head = t;
    q->tail = t;
    /* Tier 11 seventh slice: relaxed, heuristic-only -- see
     * sl_global_runq_count's own comment (runtime_core.c). */
    atomic_fetch_add_explicit(&sl_global_runq_count, 1, memory_order_relaxed);
    pthread_cond_signal(&q->not_empty);
    pthread_mutex_unlock(&q->mu);
    { sl_rt_netbreak_fn brk = SL_NETBREAK_HOOK(); if (brk) brk(); }
}

/* Bracketed push, for the two callers that are genuinely running a
 * DIFFERENT task's own code on that task's own stack while they push
 * (sl_task_submit -- spawn, pushing a brand new task; sl_task_resume --
 * some other task waking a parked one). Those callers really can be
 * async-preempted mid-q->mu-hold, freezing the run queue's lock held
 * while they sit queued, so they really do need the bracket.
 *
 * sl_worker_after_switch's own preempted branch must NOT use this, and
 * calls sl_runq_push_raw directly instead -- the fix for a genuine use-
 * after-free, root-caused from a full-process deadlock. The bracket
 * targets whatever sl_rt_current_task names, and in THAT one caller
 * sl_rt_current_task is deliberately still t itself (kept there across
 * the push so t is never in zero of the collector's root sources -- see
 * that branch's own comment). So the bracket's opening increment lands
 * on t (harmless: t isn't discoverable yet), but its matching
 * sl_rt_preempt_enable() runs AFTER pthread_mutex_unlock has made t
 * dequeue-able -- by which point another worker may already have
 * dispatched t, run it to completion, and free()d it in this very same
 * function's normal-completion branch. The decrement then lands on freed
 * memory; worse, sl_task structs are malloc'd and freed constantly here,
 * so that block is typically already recycled into a DIFFERENT, live
 * sl_task, whose preempt_disable_depth is silently knocked to -1. Its
 * next legitimate sl_rt_preempt_disable() then reads 0 instead of 1, and
 * sl_preempt_handler -- whose whole veto is 'depth != 0' -- happily
 * async-preempts that task in the middle of a critical section every one
 * of this slice's brackets exists to protect.
 *
 * Caught in the act: concurrent_compute wedged with all nine registered
 * threads spinning in sl_gc_ack_and_wait, sl_gc_stop_requested == 1 and
 * sl_gc_collecting == 1, and NO thread anywhere in sl_gc_collect. The
 * collector had been suspended mid-collection: scanning every queued
 * task's saved stack for a return address inside sl_gc_collect found it,
 * one task deep in a 3,870-entry run queue, async_preempted == 1, frame
 * chain reading ...count_primes_range -> sl_rt_maybe_yield ->
 * sl_rt_gc_checkin -> sl_gc_collect -> (libSystem) -> the preemption
 * trampoline. It had been signalled while sl_rt_gc_checkin's own bracket
 * was open -- only possible if its depth read 0 there, i.e. if it had
 * been -1 on entry. Nothing would ever dispatch it again (every worker
 * was spinning waiting for the collection it was carrying), so the
 * process spun at ~640% CPU forever. The same stray decrement, landing
 * on a task inside sl_alloc's, sl_map_put's, or malloc's bracket
 * instead, is a crash rather than a hang -- which is what most of the
 * remaining intermittent SIGSEGVs were.
 *
 * Note the bracket was never doing any USEFUL work in that caller
 * either: sl_worker_after_switch runs on the worker's own native stack,
 * and sl_preempt_handler's stack-range veto already rejects any signal
 * whose sp isn't inside the current task's own buffer. It was pure
 * hazard. */
static void sl_runq_wake_one(void);

/* Striped push: hashed by task address, then one sleeping worker woken
    to take it (sl_runq_wake_one) when wake is set. Takes no preempt
    bracket itself -- callers hold it (submit/resume) or run on the
    native stack already vetoed (after_switch preempted branch). Queued
    linkage is runq_link only; t->next is never touched here. */
static void sl_runq_stripe_push_to(sl_task *t, int wake) {
    sl_runq_stripe *q = &sl_runq_stripes[sl_runq_stripe_for(t)];
    pthread_mutex_lock(&q->mu);
    t->runq_link = NULL;
    if (q->tail) q->tail->runq_link = t; else q->head = t;
    q->tail = t;
    atomic_fetch_add_explicit(&q->count, 1, memory_order_release);
    atomic_fetch_add_explicit(&sl_global_runq_count, 1, memory_order_relaxed);
    pthread_mutex_unlock(&q->mu);
    if (wake) {
        sl_runq_wake_one();
        { sl_rt_netbreak_fn brk = SL_NETBREAK_HOOK(); if (brk) brk(); }
    }
}

static void sl_runq_stripe_push(sl_task *t) {
    sl_runq_stripe_push_to(t, 1);
}

/* Where this worker's next scan of the stripes starts. It moves one
    stripe on every pop, so each worker visits every stripe first equally
    often; the per-thread offset keeps workers from all starting at the
    same stripe (and contending on its lock).

    This is what keeps the stripes fair. The scan used to start at a
    fixed "own" stripe, hashed from pthread_self: with 16 stripes and 8
    workers at least 8 stripes had no owner, and a task hashed into one
    of those (by its address, so the same connection every time) waited
    until every owner found its own stripe empty -- which under load is
    rarely. Measured with every request's latency recorded (200 keep-alive
    connections, GET /): a p99.9 of ~300 ms, a max of ~5 s, and requests
    timing out, all from the same few connections; a single global FIFO
    had a p99.9 of 6-12 ms at the same throughput.

    Only ever called from a worker's own run loop, on its native stack
    (never async-preempted), so the thread-local needs no care. */
static _Thread_local unsigned sl_runq_scan_cursor;

static unsigned sl_runq_scan_start(void) {
    unsigned offset = (unsigned)(uintptr_t)(void *)pthread_self() * 0x9e3779b1u;
    return (offset + sl_runq_scan_cursor++) % (unsigned)SL_RUNQ_STRIPES;
}

/* Every stripe from this pop's rotating start, with trylock only: never
    blocks holding one stripe while waiting on another. NULL when every
    stripe is empty or contended. */
static sl_task *sl_runq_stripe_try_pop(void) {
    unsigned start = sl_runq_scan_start();
    for (int k = 0; k < SL_RUNQ_STRIPES; k++) {
        unsigned i = (start + (unsigned)k) % (unsigned)SL_RUNQ_STRIPES;
        sl_runq_stripe *q = &sl_runq_stripes[i];
        if (atomic_load_explicit(&q->count, memory_order_relaxed) == 0)
            continue;
        if (pthread_mutex_trylock(&q->mu) != 0)
            continue;
        sl_task *t = q->head;
        if (t) {
            q->head = t->runq_link;
            if (!q->head)
                q->tail = NULL;
            t->runq_link = NULL;
            atomic_fetch_sub_explicit(&q->count, 1, memory_order_relaxed);
            atomic_fetch_sub_explicit(&sl_global_runq_count, 1,
                                      memory_order_relaxed);
            pthread_mutex_unlock(&q->mu);
            return t;
        }
        pthread_mutex_unlock(&q->mu);
    }
    return NULL;
}

/* Striped pop in rotating order with blocking locks, locking one stripe
    at a time. */
static sl_task *sl_runq_stripe_pop_locked(void) {
    unsigned start = sl_runq_scan_start();
    for (int k = 0; k < SL_RUNQ_STRIPES; k++) {
        unsigned i = (start + (unsigned)k) % (unsigned)SL_RUNQ_STRIPES;
        sl_runq_stripe *q = &sl_runq_stripes[i];
        if (atomic_load_explicit(&q->count, memory_order_acquire) == 0)
            continue;
        pthread_mutex_lock(&q->mu);
        sl_task *t = q->head;
        if (t) {
            q->head = t->runq_link;
            if (!q->head)
                q->tail = NULL;
            t->runq_link = NULL;
            atomic_fetch_sub_explicit(&q->count, 1, memory_order_relaxed);
            atomic_fetch_sub_explicit(&sl_global_runq_count, 1,
                                      memory_order_relaxed);
            pthread_mutex_unlock(&q->mu);
            return t;
        }
        pthread_mutex_unlock(&q->mu);
    }
    return NULL;
}

/* Workers asleep on the doorbell. A runnext put or a stripe push wakes
    one only when someone is asleep -- the steady state under load is
    nobody. Sequentially consistent on both sides so a put and a worker
    going to sleep cannot miss each other: the sleeper increments this and
    THEN scans the stripes and the slots; the putter queues its task and
    THEN reads this. Whichever runs second sees the other. */
static _Atomic int sl_runq_sleepers = 0;

/* Workers spinning on the stripes before they sleep (sl_runq_spin): a
    push wakes nobody while one spins, since the spinner takes it. */
static _Atomic int sl_runq_spinners = 0;

/* One task queued: one sleeping worker woken, and none when nobody
    sleeps or a worker is spinning (sl_runq_spin), since the spinner takes
    it. Every stripe push used to take the doorbell mutex and broadcast,
    sleepers or not: a network poll resumes ~20 connections at once, so
    each poll woke every sleeper ~20 times over, to race for the tasks and
    mostly sleep again.

    The fence pairs with the sleeper's announce-then-rescan in
    sl_runq_pop_blocking: the task is on its stripe before this reads
    the count, and the sleeper is counted before it scans the stripes,
    so one of the two sees the other. A sleeper counted but not yet in
    cond_wait holds the doorbell mutex, so the signal below waits for
    it. A spinner is the same: it stops counting itself before its
    last scan of the stripes. */
static void sl_runq_wake_one(void) {
    atomic_thread_fence(memory_order_seq_cst);
    if (atomic_load_explicit(&sl_runq_spinners, memory_order_seq_cst) > 0)
        return;
    if (atomic_load_explicit(&sl_runq_sleepers, memory_order_seq_cst) == 0)
        return;
    pthread_mutex_lock(&sl_global_runq.mu);
    pthread_cond_signal(&sl_global_runq.not_empty);
    pthread_mutex_unlock(&sl_global_runq.mu);
}

/* Makes t runnable, preferring this thread's runnext slot (see
    sl_runnext's comment, sl_core.c). The caller holds a preempt bracket:
    it may be running on a task's own stack, and the slot index is a
    thread-local. A thread with no slot (reactor, timer) uses the stripes.
    A task already in the slot is displaced onto the stripes, so a burst
    of wakeups keeps only the latest one local. Through the accessor, not
    a bare read: inlined into a task's code, a bare read used the thread
    pointer from before the task last moved (SL_RT_TLS_ADDR_FN). */
static void sl_runq_ready_to(sl_task *t, int wake) {
    int idx = *sl_rt_tls_runnext_idx();
    if (idx < 0) {
        sl_runq_stripe_push_to(t, wake);
        return;
    }
    sl_task *old = atomic_exchange_explicit(&sl_runnext[idx], t,
                                            memory_order_seq_cst);
    if (old) {
        /* the slot stays counted once (now for t); old is counted again
           by its stripe push, which also wakes a sleeper */
        sl_runq_stripe_push(old);
        return;
    }
    atomic_fetch_add_explicit(&sl_global_runq_count, 1, memory_order_relaxed);
    if (wake &&
        atomic_load_explicit(&sl_runq_sleepers, memory_order_seq_cst) > 0) {
        if (sl_sched_stat_enabled())
            atomic_fetch_add_explicit(&sl_sched_stat_runnext_wakes, 1,
                                      memory_order_relaxed);
        pthread_mutex_lock(&sl_global_runq.mu);
        pthread_cond_signal(&sl_global_runq.not_empty);
        pthread_mutex_unlock(&sl_global_runq.mu);
    }
    if (wake) { sl_rt_netbreak_fn brk = SL_NETBREAK_HOOK(); if (brk) brk(); }
}

static void sl_runq_ready(sl_task *t) { sl_runq_ready_to(t, 1); }

/* wake = 0: no sleeping worker is woken for a task put in this
    thread's runnext slot. For a caller whose current task is about to
    stop running -- it parks, or it ends -- so this worker takes the slot
    itself at the top of its run loop (or, the chain's quantum spent,
    pushes it to the stripes, which wakes as usual). A wake there was
    pure cost: every sleeper woke, found the slot taken or raced this
    worker for it, and slept again; spawn + join_wait from one task on
    an 8-worker pool spent most of its time in futex wakes. Anything
    displaced, and any thread without a slot, still goes through the
    stripes and wakes. Callers: sl_task_submit_copy_joined and
    sl_task_resume_local. */

static sl_task *sl_runnext_take(int idx) {
    if (idx < 0 ||
        !atomic_load_explicit(&sl_runnext[idx], memory_order_relaxed))
        return NULL;
    sl_task *t = atomic_exchange_explicit(&sl_runnext[idx], NULL,
                                          memory_order_seq_cst);
    if (t)
        atomic_fetch_sub_explicit(&sl_global_runq_count, 1,
                                  memory_order_relaxed);
    return t;
}

/* An idle worker takes another worker's runnext task rather than sleep
    while that worker is busy with something else. Main's slot is the
    last one. */
static sl_task *sl_runnext_steal(void) {
    for (long i = 0; i < sl_pool_nworkers; i++) {
        sl_task *t = sl_runnext_take((int)i);
        if (t)
            return t;
    }
    return sl_runnext_take(SL_RUNNEXT_SLOTS - 1);
}

static void sl_runq_push(sl_runq *q, sl_task *t) {
    sl_rt_preempt_disable();
    sl_runq_push_raw(q, t);
    sl_rt_preempt_enable();
}

/* How long an idle worker looks for work -- on the stripes, and on the
    network without blocking -- before it blocks in a poll or sleeps.
    Under request/response load the next request usually arrives within
    microseconds. Without the spin, a worker that ran out of work slept
    and was woken again almost at once: at 4 workers the futex waits and
    wakes were ~40% of a plain server's CPU, its workers sat ~50% idle,
    and 4 workers served fewer requests than 1. Go's scheduler spins the
    same way, on at most half its workers, and polls the network
    (netpoll(0)) as it does. 20 us measured as well as 50 us and better
    than 5 us or 100 us; letting every worker spin cost CPU for nothing. */
#define SL_RUNQ_SPIN_NS 20000LL
#define SL_RUNQ_SPIN_POLL_NS 2000LL

/* A task off the stripes, or NULL once SL_RUNQ_SPIN_NS has passed or
    enough workers already spin. Called from sl_runq_pop_blocking with the
    doorbell mutex released. Checks in before every pop, as the run loop
    does, so a collection never misses a task between the stripe it left
    and this thread's task slot. Watches the stripes, not
    sl_global_runq_count alone: that count includes busy workers' runnext
    slots, which their owners take. */
static sl_task *sl_runq_spin(void) {
    int cap = (int)(sl_pool_nworkers / 2);
    if (cap < 1)
        cap = 1;
    if (atomic_fetch_add_explicit(&sl_runq_spinners, 1,
                                  memory_order_seq_cst) >= cap) {
        atomic_fetch_sub_explicit(&sl_runq_spinners, 1, memory_order_seq_cst);
        return NULL;
    }
    long long now = sl_rt_monotonic_ns();
    long long until = now + SL_RUNQ_SPIN_NS;
    long long next_poll = now;
    sl_task *t = NULL;
    do {
        if (atomic_load_explicit(&sl_global_runq_count, memory_order_relaxed) > 0 &&
            (t = sl_runq_stripe_try_pop()))
            break;
        /* The network too, without waiting (sl_net_worker_poll): what it
           finds is queued, and the next scan takes it. A worker blocked
           in a poll already sees everything, so this one finds the
           poller busy and goes on spinning. Spaced out so a spell is
           not one syscall after another. */
        sl_rt_netpoll_fn poll = SL_NETPOLL_HOOK();
        if (poll && now >= next_poll) {
            poll(0);
            next_poll = sl_rt_monotonic_ns() + SL_RUNQ_SPIN_POLL_NS;
            continue;
        }
        sl_cpu_relax();
    } while ((now = sl_rt_monotonic_ns()) < until);
    /* Not counted from here on, so a push from now wakes a sleeper; the
       caller scans the stripes once more for one that did not. */
    atomic_fetch_sub_explicit(&sl_runq_spinners, 1, memory_order_seq_cst);
    atomic_thread_fence(memory_order_seq_cst);
    return t;
}

/* A worker that just took a task while more wait hands the next one on:
    pushes skip waking anyone while a worker spins, so a burst (a network
    poll resumes ~20 connections at once) would otherwise be left to the
    one spinner that took the first. Each worker woken this way does the
    same, so the wakeups cascade only as far as there is work. */
static void sl_runq_took(void) {
    if (atomic_load_explicit(&sl_global_runq_count, memory_order_relaxed) > 0)
        sl_runq_wake_one();
}

static sl_task *sl_runq_pop_blocking(sl_runq *q) {
    /* Tier 11 eighth slice: bracketed entry-to-return, including the
     * cond_wait -- harmless while genuinely idle (sl_rt_current_task is
     * the thread's own idle sentinel then, never an async-preemption
     * target), and correctly protects the lock-held dequeue at the
     * bottom either way. */
    sl_rt_preempt_disable();
    int spun = 0;
    for (;;) {
        sl_task *t = sl_runq_stripe_pop_locked();
        if (t) {
            sl_runq_took();
            sl_rt_preempt_enable();
            return t;
        }
        if (atomic_load_explicit(&q->shutdown, memory_order_acquire)) {
            sl_rt_preempt_enable();
            return NULL;
        }
        if (!spun) {
            spun = 1;
            t = sl_runq_spin();
            if (t) {
                sl_runq_took();
                sl_rt_preempt_enable();
                return t;
            }
            continue;
        }
        /* Nothing to run: poll the network in the reactor thread's place
           before sleeping (sl_net_worker_poll), unless another worker
           already is. What it finds ready is queued, and the loop pops
           it -- this worker runs it, with no wakeup in between. */
        sl_rt_netpoll_fn poll = SL_NETPOLL_HOOK();
        if (poll) {
            /* A task waiting in some worker's runnext slot first, as the
               sleep below does: it counts as queued, so the poll would
               not wait for it, and nothing else may ever take it -- this
               loop polled without blocking, found the stripes empty and
               went round again, for good. */
            t = sl_runnext_steal();
            if (t) {
                sl_rt_preempt_enable();
                return t;
            }
            if (poll(1))
                continue;
        }
        pthread_mutex_lock(&q->mu);
        if (atomic_load_explicit(&q->shutdown, memory_order_relaxed)) {
            pthread_mutex_unlock(&q->mu);
            sl_rt_preempt_enable();
            return NULL;
        }
        /* Announce the sleep, THEN look at the stripes and the runnext
         * slots one last time -- the order sl_runq_wake_one and
         * sl_runq_ready rely on (see sl_runq_sleepers). A task queued
         * before the announcement is found here; one queued after it sees
         * the announcement and signals, which waits for q->mu until this
         * thread is inside cond_wait. */
        atomic_fetch_add_explicit(&sl_runq_sleepers, 1, memory_order_seq_cst);
        atomic_thread_fence(memory_order_seq_cst);
        t = sl_runq_stripe_pop_locked();
        if (!t)
            t = sl_runnext_steal();
        if (t) {
            atomic_fetch_sub_explicit(&sl_runq_sleepers, 1,
                                      memory_order_seq_cst);
            pthread_mutex_unlock(&q->mu);
            sl_runq_took();
            sl_rt_preempt_enable();
            return t;
        }
        pthread_cond_wait(&q->not_empty, &q->mu);
        atomic_fetch_sub_explicit(&sl_runq_sleepers, 1, memory_order_seq_cst);
        if (sl_sched_stat_enabled())
            atomic_fetch_add_explicit(&sl_sched_stat_idle_wakes, 1,
                                      memory_order_relaxed);
        pthread_mutex_unlock(&q->mu);
        spun = 0;
    }
}

/* Not called from anywhere yet -- program.c's own main() emission
 * always ends by calling exit() directly (sl_main_task_entry), which
 * tears down every OS thread, pool workers included, without needing
 * a graceful queue shutdown first. A real caller belongs to the
 * deferred signal-handling redesign, not improvised here; kept
 * (rather than deleted) since the pool's own tests already depend on
 * it directly and it isn't dead in the sense sl_gc_cleanup_handler
 * was -- there IS a real future caller, just not yet. */
__attribute__((unused))
static void sl_runq_shutdown(sl_runq *q) {
    pthread_mutex_lock(&q->mu);
    atomic_store_explicit(&q->shutdown, 1, memory_order_release);
    /* broadcast, not signal -- a signal wakes exactly one worker, the
     * rest sleep forever and pthread_join hangs. Setting the flag
     * under the same lock pop_blocking checks it under closes the
     * standard lost-wakeup window. Does not drain: any task still
     * queued when shutdown is called is simply never run -- a real
     * drain policy belongs to the deferred signal-handling redesign,
     * not improvised here. */
    pthread_cond_broadcast(&q->not_empty);
    pthread_mutex_unlock(&q->mu);
}

SL_API void sl_task_submit(void (*entry)(void *), void *arg) {
    sl_task *t = sl_task_acquire(entry, arg);
    t->entry_arg = arg;
    sl_rt_preempt_disable();
    sl_runq_ready(t);
    sl_rt_preempt_enable();
    if (sl_sched_stat_enabled())
        atomic_fetch_add_explicit(&sl_sched_stat_submit, 1,
                                  memory_order_relaxed);
}

SL_API void sl_task_submit_copy_to(void (*entry)(void *), const void *src,
                                   size_t n, int wake, const char *spawn_at) {
    sl_task *t = sl_task_grab();
    if (n <= sizeof(t->entry_arg_store)) {
        memcpy(t->entry_arg_store, src, n);
        t->entry_arg = t->entry_arg_store;
    } else {
        void *p = malloc(n);
        if (!p) {
            fprintf(stderr, "slang: out of memory submitting task\n");
            exit(1);
        }
        memcpy(p, src, n);
        t->entry_arg = p;
        t->entry_arg_owned = 1;
    }
    t->spawn_at = spawn_at;
    sl_task_stack_init(t, entry, t->entry_arg);
    sl_rt_preempt_disable();
    sl_runq_ready_to(t, wake);
    sl_rt_preempt_enable();
    if (sl_sched_stat_enabled())
        atomic_fetch_add_explicit(&sl_sched_stat_submit, 1,
                                  memory_order_relaxed);
}

SL_API void sl_task_submit_copy(void (*entry)(void *), const void *src,
                                size_t n, const char *spawn_at) {
    sl_task_submit_copy_to(entry, src, n, 1, spawn_at);
}

/* A spawn whose join_wait is the very next thing its task does
    (codegen marks `let h = spawn f(..);` directly followed by
    `join_wait(h)`, and `join_wait(spawn f(..))`): the spawner parks at
    once, so this worker runs the child itself -- see
    sl_runq_ready_to. If anything else stops the spawner first (a
    preemption yield, a collection), the worker still reaches its run
    loop and the slot the same way. */
SL_API void sl_task_submit_copy_joined(void (*entry)(void *), const void *src, size_t n) {
    sl_task_submit_copy_to(entry, src, n, 0, NULL);
}

/* Tier 11 fourth slice: generic park/resume primitives -- the pieces
 * chan_send/recv (RUNTIME_CONTAINERS) park through, and every future
 * net/time parking site will too. Caller contract for sl_task_park:
 * sl_rt_current_task must already be registered wherever it needs to
 * be found for wakeup (e.g. a channel's own wait list, via its `next`
 * field) AND the caller must currently hold held_mu -- the SAME lock
 * protecting that registration. This function does NOT unlock held_mu
 * itself: a parked task cannot use a plain condvar-style 'unlock, then
 * block' sequence, since sl_ctx_switch has no equivalent of a condvar
 * wait's OS-guaranteed atomic unlock-and-block. Unlocking here, before
 * the switch, would open a lost-wakeup race -- a concurrent
 * sl_task_resume could find this task on its wait list and try to
 * switch into t->rsp BEFORE the switch below has actually written it.
 * held_mu stays locked across the switch instead, and is only unlocked
 * by sl_worker_after_switch, once, immediately after the switch
 * safely completes -- on this SAME OS thread (the task's own code
 * locks it; that same physical thread, now running scheduler code,
 * unlocks it a few instructions later), so this never violates
 * POSIX's per-thread mutex-ownership rule despite the task having
 * logically moved from application code to scheduler code in
 * between. */
/* A park's or resume's shard of the parked registry, counting the times
 * someone else held it (SLANG_SCHED_STAT park_lock_waits). */
static void sl_parked_shard_lock(sl_parked_shard *ps) {
    if (pthread_mutex_trylock(&ps->mu) == 0)
        return;
    if (sl_sched_stat_enabled())
        atomic_fetch_add_explicit(&sl_sched_stat_park_lock_waits, 1,
                                  memory_order_relaxed);
    pthread_mutex_lock(&ps->mu);
}

__attribute__((noinline))
static void sl_task_park(pthread_mutex_t *held_mu) {
    /* Tier 11 eighth slice: bracketed entry through the switch's own
     * resume point, not just the registry-shard-held stretch -- protects the
     * whole park-registration-then-switch-out transition, the same
     * shape sl_task_yield_now/the async trampoline itself use for the
     * identical class of mid-transition hazard. */
    sl_rt_preempt_disable();
    sl_task *t = SL_RT_TLS_CUR(); /* not bare: SL_RT_TLS_ADDR_FN */
    sl_parked_shard *ps = sl_parked_for(t);
    sl_parked_shard_lock(ps);
    t->parked_prev = NULL;
    t->parked_next = ps->head;
    if (ps->head)
        ps->head->parked_prev = t;
    ps->head = t;
    t->on_parked = 1;
#ifdef SL_TSAN
    /* Unlock held_mu on t->tsan_fiber (the same fiber that locked it) so
       TSan preserves mutex lockset tracking; tsan_switching blocks run-loop
       dispatch until sl_worker_after_switch finishes saving t->rsp. */
    t->park_mu = NULL;
    t->parked = 1;
    atomic_store_explicit(&t->tsan_switching, 1, memory_order_release);
    pthread_mutex_unlock(&ps->mu);
    if (held_mu) pthread_mutex_unlock(held_mu);
    SL_SWITCH_TO_NATIVE(t);
#else
    pthread_mutex_unlock(&ps->mu);
    t->park_mu = held_mu;
    t->parked = 1;
    SL_ASAN_TO_NATIVE(t);
#endif
    sl_ctx_switch(&t->rsp, SL_RT_TLS_NATIVE_RSP());
    /* resumes here once re-submitted (sl_task_resume) and re-switched-
       into by some worker */
    SL_ASAN_TASK_RESUMED(t);
    sl_task_set_wait(t, NULL);
    sl_rt_preempt_enable();
}

/* Called by whoever finds a match (e.g. sl_chan_send finding a waiting
 * receiver) while still holding the SAME lock that protects the
 * primitive-specific wait list t was just removed from -- t->next is
 * free to reuse the moment this is called.
 *
 * t's registry shard stays locked across BOTH the removal and the
 * run-queue push below (it was sl_gc_mu, before the registry was
 * sharded; see sl_parked) -- unlocking in between (the original,
 * buggy shape) leaves a real window where t is registered in NONE of
 * the collector's three root sources (not in the parked registry anymore,
 * not yet on sl_global_runq, and not any registered thread's
 * task_slot either, since t isn't running on any OS thread right
 * now). A collection landing in that exact window walks all three
 * sources, finds t nowhere, and never marks t->entry_arg or t's
 * safepoint chain -- silently collecting whatever GC objects t alone
 * still references (e.g. a value just received via chan_recv,
 * sitting in t's own safepoint roots, waiting for t to resume and use
 * it) out from under it. Reproduced directly via a standalone
 * chan_recv-parking stress case (many workers pulling off a shared
 * chan under real GC pressure): a received struct's own fields read
 * back as changed-in-place moments after receipt, sometimes read as a
 * heap pointer, sometimes zeroed -- exactly the signature of another
 * allocation's malloc() call reusing memory this task still legitimately
 * held live. Holding the shard across the push closes the window
 * entirely: t is always in at least one of the three sources, and a
 * collection, which holds every shard while it walks them, cannot run
 * in between. Safe against deadlock because the established lock order
 * in this runtime is sl_gc_mu, then the shards, then the run queues'
 * locks: the push only ever takes run-queue locks, never a shard or
 * sl_gc_mu.
 *
 * Only half the story on its own, though: closing this window makes t
 * visible to the run-queue walk, and that walk had to start scanning a
 * queued task's SAFEPOINT CHAIN too before being visible there meant
 * anything for a resumed task (it used to mark entry_arg only, on the
 * -- true until this slice -- assumption that a queued task hasn't
 * started running and so has no chain). Same failure signature, same
 * repro; see sl_gc_collect's run-queue walk (runtime_gc.c). */
static void sl_task_resume_to(sl_task *t, int wake) {
    /* Tier 11 eighth slice: protects the CALLING thread's own current
     * task (sl_rt_current_task) -- t itself isn't running anywhere
     * right now, so it isn't a preemption target; whoever is executing
     * this function's own lock manipulation is. sl_runq_push below
     * takes its own nested bracket too (harmless, composes). */
    sl_rt_preempt_disable();
    sl_parked_shard *ps = sl_parked_for(t);
    sl_parked_shard_lock(ps);
    if (t->on_parked) {
        if (t->parked_prev)
            t->parked_prev->parked_next = t->parked_next;
        else
            ps->head = t->parked_next;
        if (t->parked_next)
            t->parked_next->parked_prev = t->parked_prev;
        t->parked_next = NULL;
        t->parked_prev = NULL;
        t->on_parked = 0;
    }
    sl_runq_ready_to(t, wake);
    pthread_mutex_unlock(&ps->mu);
    sl_rt_preempt_enable();
    if (sl_sched_stat_enabled())
        atomic_fetch_add_explicit(&sl_sched_stat_resume, 1,
                                  memory_order_relaxed);
}

static void sl_task_resume(sl_task *t) { sl_task_resume_to(t, 1); }

/* sl_task_resume from a task that is ending, so its worker takes t
    itself next: see sl_runq_ready_to. */
static void sl_task_resume_local(sl_task *t) { sl_task_resume_to(t, 0); }

/* Tier 11 seventh slice: cooperative preemption's own yield primitive --
 * called from sl_rt_maybe_yield (runtime_core.c) once a task decides
 * it's run long enough, with someone else waiting, to give up its OS
 * thread voluntarily. Deliberately does NOT push t onto sl_global_runq
 * itself before switching out -- a design review caught a real,
 * TSan-would-catch-it race in an earlier draft that did exactly that:
 * sl_ctx_switch only writes *old_rsp_slot (here, &t->rsp) AFTER saving
 * this thread's own callee-saved registers, so pushing t first makes it
 * visible to sl_runq_pop_blocking (and thus dequeue-able by a DIFFERENT
 * idle worker) while t->rsp still holds a STALE value from t's previous
 * switch-out -- that worker can then sl_ctx_switch into a stale rsp
 * while THIS thread is still physically executing on t's stack,
 * corrupting it (or, for a task on its very first-ever stint, whose rsp
 * was never yet written by a real switch-out at all, re-entering its
 * trampoline from the top on a stack this thread is mid-execution on).
 * Exactly the same hazard sl_task_park's own comment above documents
 * for held_mu and the parked-task registry -- the fix here is the same
 * shape: don't make t discoverable until AFTER the switch has safely
 * completed. sl_worker_after_switch does the push instead, once this
 * function's sl_ctx_switch call has returned control to some OTHER
 * thread's worker loop -- at which point t->rsp is guaranteed valid. */
__attribute__((noinline))
static void sl_task_yield_now(void) {
    sl_rt_preempt_disable();
    sl_task *t = SL_RT_TLS_CUR(); /* not bare: SL_RT_TLS_ADDR_FN */
    t->preempted = 1;
    if (sl_sched_stat_enabled())
        atomic_fetch_add_explicit(&sl_sched_stat_preempt_yield, 1,
                                  memory_order_relaxed);
    SL_SWITCH_TO_NATIVE(t);
    sl_ctx_switch(&t->rsp, SL_RT_TLS_NATIVE_RSP());
    SL_ASAN_TASK_RESUMED(t);
    /* resumes here once some worker's run loop dispatches this task
       again -- run_start_ns is reset fresh by that dispatch (see
       sl_worker_run_loop below), so the next sample-interval check
       starts counting from zero, not from this task's pre-yield start
       time. */
    sl_rt_preempt_enable();
}

/* --mem-verify, at the end of main: give spawned tasks up to `ns` to finish
 * before the live count is read. A task finishing just after main is done
 * with what it was given (its arguments, its join) only once it returns;
 * reading the count first made the result depend on scheduling (a test
 * leaking 0 blocks one run and 3,212 the next). Main yields its worker,
 * then sleeps briefly while any task is still alive. */
/* The --mem-verify check at the end of main. Spawned tasks still running
 * (sl_rt_verify_wait gave them time) hold what they use, so the count
 * cannot be judged: reported as BUSY, not failed. */
static unsigned long long sl_rt_verify_live(void) {
    sl_mem_stats s = sl_mem_stats_get();
    return (unsigned long long)(s.tier3_allocs - s.tier3_frees);
}

SL_API int sl_rt_mem_verify_exit(void) {
    long long running = atomic_load(&sl_rt_active_spawns);
    /* Dead blocks can wait in an ORC root buffer, which is per task:
       main's is collected here, and a spawned task collects its own as
       it finishes (sl_orc_task_done). A task that panicked is collected
       by its worker after it switches out, which may not have happened
       yet, so wait -- at most 200 ms -- for the count to stop moving. */
    sl_orc_collect();
    if (running == 0 && sl_rt_verify_live() != 0) {
        unsigned long long prev = sl_rt_verify_live();
        int stable = 0;
        for (int i = 0; i < 100 && stable < 3 && prev != 0; i++) {
            struct timespec ts = {0, 2000000};
            sl_rt_preempt_disable();
            nanosleep(&ts, NULL);
            sl_rt_preempt_enable();
            sl_orc_collect();
            unsigned long long cur = sl_rt_verify_live();
            stable = cur == prev ? stable + 1 : 0;
            prev = cur;
        }
    }
    sl_mem_stats s = sl_mem_stats_get();
    if (running > 0 && s.tier3_allocs != s.tier3_frees) {
        fprintf(stderr,
                "slang-mem-verify BUSY: %lld spawned task(s) still running at "
                "exit; live=%llu not judged\n",
                running,
                (unsigned long long)(s.tier3_allocs - s.tier3_frees));
        return 0;
    }
    return sl_mem_verify_check();
}

SL_API void sl_rt_verify_wait(long long ns) {
    long long start = sl_rt_monotonic_ns();
    while (atomic_load(&sl_rt_active_spawns) > 0 &&
           sl_rt_monotonic_ns() - start < ns) {
        sl_task_yield_now();
        if (atomic_load(&sl_rt_active_spawns) > 0) {
            struct timespec ts = {0, 1000000};
            sl_rt_preempt_disable();
            nanosleep(&ts, NULL);
            sl_rt_preempt_enable();
        }
    }
}

/* Shared post-switch dispatch: must run identically after ANY
 * sl_ctx_switch call that could return either a finished OR a parked
 * task -- not just the ones sl_worker_run_loop's own iteration makes.
 * main()'s own one-off switch-in (program.c) uses this too, since
 * main's top-level task can now park exactly like any spawned task
 * can. */
static void sl_worker_after_switch(sl_task *t) {
    SL_TSAN_ACQUIRE(t);
    if (t->preempted) {
        /* Tier 11 seventh slice: t's sl_ctx_switch has already safely
         * completed by the time we're running here (this IS the code
         * that ran right after that switch), so t->rsp is guaranteed
         * valid -- now it's safe to make t discoverable again. Push
         * BEFORE clearing sl_rt_current_task, not after: t stays
         * reachable via this thread's own task_slot (which dereferences
         * sl_rt_current_task, still == t here) for the whole push, so
         * it's in >=1 of the collector's three root sources at every
         * instant -- clearing first would open exactly the zero-source
         * window sl_task_resume's own comment above describes. */
        t->preempted = 0;
        /* Stopped running, like a park below: stamped before the push,
           after which another worker may already be running t. */
        SL_TSAN_RELEASE(t);
        sl_runq_stripe_push(t); /* raw stripe push, no bracket -- same
            reason as the old sl_runq_push_raw call here: sl_rt_current_task
            is deliberately still t, and a bracket would decrement freed
            memory after another worker finishes t. Native stack vetoed. */
        SL_RT_TLS_SET_CUR(&sl_rt_task_storage); /* the LAST thing this
            branch does, and deliberately not a dereference of t: after
            the push above, t may already be running, finished, and freed
            on another worker. */
        return;
    }
    if (t->parked) {
        t->parked = 0;
        /* Stamped while t is still ours: once mu is unlocked another
           thread may resume it. A minor already waiting on this thread
           has not marked yet, so it will still scan t (the stamp says it
           has not been scanned since). */
        pthread_mutex_t *mu = t->park_mu;
        t->park_mu = NULL;
        SL_RT_TLS_SET_CUR(&sl_rt_task_storage); /* MUST happen before
            the unlock below, not after: the registry's task_slot
            dereferences through sl_rt_current_task at any time,
            including immediately after mu is unlocked and some OTHER
            thread could already be resuming t. */
        if (mu) pthread_mutex_unlock(mu);
#ifdef SL_TSAN
        SL_TSAN_RELEASE(t);
        atomic_store_explicit(&t->tsan_switching, 0, memory_order_release);
#endif
        return;
    }
    sl_task_drop_arena(t);
    /* Finished: its cycle roots go with it (current task still t, so
       this is t's buffer; already empty unless t panicked). */
    sl_orc_task_done();
    SL_RT_TLS_SET_CUR(&sl_rt_task_storage); /* MUST happen before
        the release below, not after -- same reasoning as the parked
        case above. */
    sl_task_release(t);
}

/* Fixed-capacity worker array -- generous, not sized to any real
 * machine's core count; sl_pool_start's own floor/sysconf logic
 * (further down) is what actually decides how many of these get
 * used. Declared here, ahead of sl_worker_run_loop -- moved up from
 * its original spot next to sl_pool_start specifically so
 * sl_worker_run_loop (the first real user of sl_pool_slots) has both
 * SL_POOL_MAX_WORKERS and the slot type available at its own
 * definition site, same ordering reason as every other forward-
 * declaration in this codebase. */
/* SL_DEV_DECL_BEGIN */
#define SL_POOL_MAX_WORKERS 256
/* SL_DEV_DECL_END */
_Static_assert(SL_RUNNEXT_SLOTS == SL_POOL_MAX_WORKERS + 1,
               "one runnext slot per pool worker, plus main's");
static pthread_t sl_pool_workers[SL_POOL_MAX_WORKERS];

/* Tier 11 eighth slice (async preemption): the 'current occupant'
 * table -- lets the ticker thread (below) discover which task each
 * worker is CURRENTLY running, something nothing before this slice
 * needed (sl_rt_current_task is thread-local, only readable from a
 * worker's own thread). .tid is written by each worker itself, once,
 * as literally its first action -- BEFORE it ever touches .cur --
 * closing a real startup race an early design review caught: if the
 * pool-starting thread wrote .tid instead, after pthread_create
 * returns, a freshly-started worker could begin dispatching (setting
 * its own .cur) before .tid was populated, letting the ticker
 * pthread_kill an uninitialized pthread_t. .cur is set by
 * sl_worker_run_loop right where run_start_ns is already reset (a
 * fresh dispatch, a resume-from-park, and a resume-from-preemption-
 * yield all funnel through that one line), and cleared right after
 * sl_worker_after_switch returns -- an idle worker's slot always
 * reads NULL, so the ticker never targets a worker with nothing
 * running on it. */
typedef struct sl_pool_slot {
    _Atomic(pthread_t) tid;
    _Atomic(sl_task *) cur;
    pthread_mutex_t mu; /* see sl_pool_slots' mutex comment below */
} sl_pool_slot;
/* Plus one for main's own thread (SL_POOL_MAIN_SLOT): the ticker never
 * looks at it (its loop stops at SL_POOL_MAX_WORKERS), but sl_gc_stw_sync
 * reads it to hold back its stop signal while main's thread runs a task
 * inside a preempt bracket. */
/* SL_DEV_DECL_BEGIN */
#define SL_POOL_MAIN_SLOT SL_POOL_MAX_WORKERS
/* SL_DEV_DECL_END */
static sl_pool_slot sl_pool_slots[SL_POOL_MAX_WORKERS + 1];

/* Tier 11 eighth slice: a genuine use-after-free the atomic .cur field
 * alone cannot close, found only by tracing concurrent_compute's own
 * crashes down to it (many other fixes in this same slice narrowed but
 * never eliminated its crash rate, because this bug is unrelated to
 * any of them). sl_worker_after_switch's own 'normal completion'
 * branch (below) calls sl_task_release(t) directly, and the
 * ticker thread (further down) doesn't just read .cur to decide
 * whether to act -- it DEREFERENCES the sl_task it names
 * (t->run_start_ns, t->async_preempt_pending) before ever sending a
 * signal. Clearing .cur to NULL before sl_task_release (see
 * sl_worker_run_loop's own comment) only removes ONE interleaving --
 * the ticker reading .cur AFTER the clear sees NULL correctly -- it
 * does nothing about the ticker having ALREADY read a valid, non-NULL
 * t a moment earlier and now being mid-dereference of it while this
 * thread concurrently frees it. Nothing about the async-preemption
 * VETO (sl_preempt_handler's stack-range check) touches this either:
 * that veto only protects against a wrongly-REDIRECTED preemption, not
 * against the ticker's own plain memory read racing a free(). This
 * mutex serializes the two: the ticker holds it across each slot's own
 * read-then-dereference-then-signal-decision (below), and
 * sl_worker_run_loop holds it across clearing .cur through
 * sl_worker_after_switch's own return (which is where the free, when
 * it happens, actually happens) -- so a completing task's struct is
 * never freed while the ticker could still be looking at it, and the
 * ticker never sees a torn read. Held only briefly by either side (a
 * few field accesses, no syscalls except pthread_kill, called AFTER
 * this lock is released -- see the ticker's own comment), so
 * contention is not expected to matter at this pool's scale. */
/* One mutex per slot (sl_pool_slot.mu), initialized by sl_pool_start
 * before any worker or the ticker runs. It was one mutex for the whole
 * table, which every worker took after every switch back from a task:
 * under request/response load that is a lock and unlock per request per
 * worker, all on one cache line, and its futex wakes were ~7% of server
 * CPU at 4 workers. The ticker only ever looks at one slot at a time, so
 * a worker now contends with the ticker alone, and only on its own slot.
 *
 * One slot's mutex is enough because a task leaves worker i -- freed,
 * queued again after a preemption, or made resumable by unlocking its
 * park_mu -- only inside sl_worker_after_switch, which worker i runs
 * holding slot i's mutex, after clearing slot i's .cur. So while the
 * ticker holds slot i's mutex and reads a non-NULL .cur, that task cannot
 * be running, finishing or freed anywhere else. Main's thread (slot -1)
 * is never in the table and never was under the old lock either. */

/* slot_idx: this thread's index into sl_pool_slots, or -1 -- the
 * latter for main's own original OS thread, which also reaches this
 * function (program.c, once main's top-level task itself parks and
 * this thread joins the general worker loop) but is NOT one of
 * sl_pool_workers[] and has no real slot. Tier 11 eighth slice's own
 * scope note: the async-preemption ticker only ever targets
 * sl_pool_workers[] threads, so a task that happens to run on main's
 * original thread stays cooperative-preemption-only -- -1 skips the
 * occupant-table writes below entirely rather than indexing with a
 * meaningless value, the direct expression of that same scope
 * decision in code, not a workaround for it. */
/* How stale the last network poll may get before a worker between two
 * tasks looks at the reactor's set itself, without blocking. A worker
 * that runs out of work already polls (sl_runq_spin), but one that never
 * does -- a run queue that stays full -- would otherwise leave every
 * readiness to the reactor thread, which then sat in epoll_wait and woke
 * for each batch of events: on the PG bench (3 workers, c64) 4,800 wakes
 * a second, 0.29 of the server's 0.66 context switches a request and 7.7
 * of its ~61 us of CPU a request. Go has no such thread: an M that runs
 * out of work polls, and sysmon does every 10 ms. */
#define SL_NETPOLL_BUSY_NS 100000LL

/* Record t as running on slot `slot` (release: visible to the ticker
 * before any signal based on it could land), and after the switch back,
 * clear it and finish t's switch under the slot's mutex (see the mutex
 * comment above for the use-after-free that closes). */
SL_API_INLINE void sl_pool_slot_occupy(long slot, sl_task *t) {
    atomic_store_explicit(&sl_pool_slots[slot].cur, t, memory_order_release);
}
SL_API_INLINE void sl_pool_slot_vacate(long slot, sl_task *t) {
    pthread_mutex_lock(&sl_pool_slots[slot].mu);
    atomic_store_explicit(&sl_pool_slots[slot].cur, NULL, memory_order_release);
    sl_worker_after_switch(t);
    pthread_mutex_unlock(&sl_pool_slots[slot].mu);
}

SL_API void sl_worker_run_loop(long slot_idx) {
    /* Main's thread (-1) books its tasks in SL_POOL_MAIN_SLOT, which the
     * ticker does not scan: its tasks stay cooperative-only, as before. */
    long occ = slot_idx >= 0 ? slot_idx : SL_POOL_MAIN_SLOT;
    /* When the running chain of runnext tasks began: a runnext task
     * inherits it as its own run_start_ns, so the chain as a whole gets
     * one quantum (as Go's inheritTime does). */
    long long chain_start = 0;
    for (;;) {
        /* checkin BEFORE touching the queue at all -- as long as
         * nothing between two checkin calls itself yields a checkin/ack
         * opportunity, no collection can reach quiescence (let alone
         * mark phase) while this thread is anywhere inside the
         * pop+assign stretch below, regardless of what it's doing. This
         * makes pop+assign atomic with respect to collections by
         * construction, not by narrowing a window -- see
         * sl_runq_pop_blocking's own comment for the empirically-found
         * race this closes (Tier 11 plan). */
        long long now = sl_rt_monotonic_ns();
        sl_rt_netpoll_fn poll = SL_NETPOLL_HOOK();
        if (poll &&
            now - atomic_load_explicit(&sl_rt_netpoll_last_ns,
                                       memory_order_relaxed) >= SL_NETPOLL_BUSY_NS) {
            /* What it finds goes onto the run queues, behind what is
               there; it checks in again before it returns. */
            sl_rt_preempt_disable();
            poll(0);
            sl_rt_preempt_enable();
            now = sl_rt_monotonic_ns();
        }
        int inherited = 0;
        sl_task *t = sl_runnext_take(sl_rt_runnext_idx);
        if (t) {
            if (now - chain_start < SL_PREEMPT_QUANTUM_NS) {
                inherited = 1;
            } else {
                /* the chain has had its quantum: t goes to the back of
                   the fair queue like anything else */
                sl_runq_stripe_push(t);
                t = NULL;
            }
        }
        if (!t)
            t = sl_runq_stripe_try_pop();
        if (!t) {
            t = sl_runq_pop_blocking(&sl_global_runq);
            now = sl_rt_monotonic_ns(); /* it may have slept */
        }
        if (!t) break; /* shutdown */
#ifdef SL_TSAN
        while (atomic_load_explicit(&t->tsan_switching, memory_order_acquire) != 0)
            sched_yield();
        SL_TSAN_ACQUIRE(t);
#endif
        SL_RT_TLS_SET_CUR(t);
        if (sl_sched_stat_enabled())
            atomic_fetch_add_explicit(&sl_sched_stat_dispatch, 1,
                                      memory_order_relaxed);
        /* Tier 11 seventh slice: fresh quantum clock for every dispatch
         * -- a fresh submit, a resume-from-park, AND (new) a resume-from-
         * preemption-yield all funnel through this one line, so
         * sl_rt_maybe_yield's run_start_ns comparison always measures
         * this stint, never a stale one from before the last switch-out. */
        if (!inherited)
            chain_start = now;
#ifdef SL_TSAN
        sl_pool_slot_occupy(occ, t);
        SL_SWITCH_TO_TASK(t);
        t->run_start_ns = chain_start;
#else
        t->run_start_ns = chain_start;
        /* Tier 11 eighth slice: publish t as this slot's occupant right
         * where run_start_ns is already reset -- a fresh submit, a
         * resume-from-park, and a resume-from-preemption-yield all
         * funnel through this one line, so the ticker's own quantum
         * check (mirroring sl_rt_maybe_yield's) is always measuring
         * this exact stint. release: must be visible to the ticker
         * thread (a different thread entirely) before any signal based
         * on seeing it could land. */
        sl_pool_slot_occupy(occ, t);
        SL_SWITCH_TO_TASK(t);
#endif
        sl_ctx_switch(&sl_rt_native_rsp, t->rsp);
        /* resumes here once t either finishes or parks */
        SL_ASAN_NATIVE_RESUMED(t);
        /* Tier 11 eighth slice: .cur cleared BEFORE sl_worker_after_switch,
         * not after, AND both now held under the slot's own mutex (its
         * comment above has the full story) -- sl_worker_after_switch's
         * own 'normal completion' branch calls sl_task_release(t), and the
         * ticker thread dereferences whatever .cur names before ever
         * deciding to signal, not just checks it for non-NULL. Clearing
         * .cur earlier alone only narrows that race; the mutex is what
         * actually closes it, by making 'the ticker reads and
         * dereferences .cur for this slot' and 'this thread clears .cur
         * and (maybe) frees t' mutually exclusive. Safe to hold across
         * the WHOLE sl_worker_after_switch call, not just the free: that
         * function never itself reads .cur, only t (its own parameter)
         * and sl_rt_current_task, so nothing about holding the lock
         * slightly longer than strictly required changes what it does. */
        sl_pool_slot_vacate(occ, t);
    }
}

static void sl_rt_install_altstack(void); /* defined below, before the preempt handler */

static void *sl_worker_loop(void *arg) {
    long slot_idx = (long)(intptr_t)arg;
    /* Tier 11 eighth slice: this worker's OWN first action, before
     * sl_rt_register_thread or anything else -- see sl_pool_slots' own
     * comment for the startup race this ordering closes. */
    atomic_store_explicit(&sl_pool_slots[slot_idx].tid, pthread_self(), memory_order_release);
    sl_rt_runnext_idx = (int)slot_idx;
    sl_rt_install_altstack();
    sl_rt_register_thread();
    sl_worker_run_loop(slot_idx);
    sl_rt_unregister_thread(); /* this loop can only be left via
        shutdown, at which point this OS thread is about to exit for
        good -- omitting this would leave a registry node pointing at
        TLS about to be torn down. */
    return NULL;
}

#if defined(__aarch64__)
/* The register block the arm64 trampoline builds (sl_sched.c). Offsets are
 * fixed by the assembly; the static asserts keep the two in step. */
typedef struct {
    uint64_t x[31];          /* 0..247 */
    uint64_t sp;             /* 248 */
    uint64_t nzcv;           /* 256 */
    uint64_t fpsr;           /* 264 */
    uint64_t fpcr;           /* 272 */
    uint64_t pad;            /* 280 */
    __uint128_t q[32];       /* 288..799 */
} sl_arm_frame;
_Static_assert(offsetof(sl_arm_frame, sp) == 248, "arm64 frame: sp");
_Static_assert(offsetof(sl_arm_frame, nzcv) == 256, "arm64 frame: nzcv");
_Static_assert(offsetof(sl_arm_frame, fpsr) == 264, "arm64 frame: fpsr");
_Static_assert(offsetof(sl_arm_frame, q) == 288, "arm64 frame: q");
_Static_assert(sizeof(sl_arm_frame) <= 816, "arm64 frame: size");

#define SL_ARM_NZCV_MASK 0xF0000000ULL

/* Called from the trampoline's tail with preemption still disabled, so
 * the task cannot move to another OS thread between here and the signal
 * it raises. Records where the block is. On Linux it returns and the
 * assembly raises SIGUSR2 itself (see sl_sched.c on why); on Apple it
 * raises the signal here. Either way control never comes back past the
 * signal: the handler redirects pc to where the task was interrupted. */
__attribute__((used)) void sl_preempt_arm_resume(void *frame) {
    sl_task *t = sl_rt_current_task;
    t->async_resume_frame = frame;
#if defined(__APPLE__)
    pthread_kill(pthread_self(), SIGUSR2);
    /* A signal sent to the calling thread is delivered before
       pthread_kill returns. If some platform ever did not, carrying on
       would run arbitrary code with the wrong registers; fail loudly. */
    fprintf(stderr, "slang: internal error: preemption resume signal was "
                    "not delivered synchronously\n");
    abort();
#endif
}

/* SIGUSR2: restore the interrupted task's registers through the signal
 * context, so the kernel sets every one of them -- and pc -- atomically
 * on sigreturn. See the aarch64 trampoline in sl_sched.c. */
static void sl_preempt_resume_handler(int sig, siginfo_t *si, void *uctx_raw) {
    (void)sig; (void)si;
    sl_task *t = sl_rt_current_task;
    if (!t || !t->async_resume_frame)
        return;              /* not ours: nothing of slang's raised it */
    sl_arm_frame *f = (sl_arm_frame *)t->async_resume_frame;
    ucontext_t *uc = (ucontext_t *)uctx_raw;
#if defined(__linux__)
    for (int i = 0; i < 31; i++)
        uc->uc_mcontext.regs[i] = f->x[i];
    uc->uc_mcontext.sp = f->sp;
    uc->uc_mcontext.pc = (uint64_t)(uintptr_t)t->async_orig_pc;
    uc->uc_mcontext.pstate = (uc->uc_mcontext.pstate & ~SL_ARM_NZCV_MASK) |
                             (f->nzcv & SL_ARM_NZCV_MASK);
    /* Vector state deliberately untouched: the assembly restored it before
       raising the signal, so the kernel's frame already holds it. */
#elif defined(__APPLE__)
    for (int i = 0; i < 29; i++)
        uc->uc_mcontext->__ss.__x[i] = f->x[i];
    __darwin_arm_thread_state64_set_fp(uc->uc_mcontext->__ss, f->x[29]);
    __darwin_arm_thread_state64_set_lr_fptr(uc->uc_mcontext->__ss,
                                            (void *)(uintptr_t)f->x[30]);
    __darwin_arm_thread_state64_set_sp(uc->uc_mcontext->__ss, f->sp);
    __darwin_arm_thread_state64_set_pc_fptr(uc->uc_mcontext->__ss,
                                            t->async_orig_pc);
    uc->uc_mcontext->__ss.__cpsr =
        (uint32_t)((uc->uc_mcontext->__ss.__cpsr & ~SL_ARM_NZCV_MASK) |
                   (f->nzcv & SL_ARM_NZCV_MASK));
    for (int i = 0; i < 32; i++)
        uc->uc_mcontext->__ns.__v[i] = f->q[i];
    uc->uc_mcontext->__ns.__fpsr = (uint32_t)f->fpsr;
    uc->uc_mcontext->__ns.__fpcr = (uint32_t)f->fpcr;
#endif
    t->async_resume_frame = NULL;
    /* The x86_64 trampoline releases this with `lock decl` as its last
       instruction before the jump. Here the last instant is inside this
       handler: SIGUSR1 is blocked in its sa_mask, so no preemption can land
       between this and sigreturn completing. */
    atomic_fetch_sub_explicit(&t->preempt_disable_depth, 1, memory_order_acq_rel);
}
#endif

/* An alternate signal stack for the calling thread. The preemption
 * handlers run on it (SA_ONSTACK), so the kernel never writes a signal
 * frame onto a task stack. Every thread that runs tasks needs one: the
 * workers and the main thread, since a task preempted on one thread can
 * resume on another.
 *
 * arm64: a signal frame is at least ~4.6KB and larger with SVE state,
 * against an 8KB initial task stack, and the resume signal lands below
 * the trampoline's 816-byte block on top of that.
 *
 * x86_64: the frame goes below the interrupted sp minus the 128-byte red
 * zone, and on Darwin the first word it writes, &uc->uc_mcontext at
 * sp - 136, is exactly the async trampoline's resume-target slot. For
 * the one instruction between the trampoline's final `lea 144(%rsp),
 * %rsp` and its `jmp *-136(%rsp)`, that slot is below the red zone. A
 * SIGUSR1 landing there was vetoed by the handler (pc inside the
 * trampoline) -- but only after the kernel had overwritten the slot
 * with the uc_mcontext pointer, so the jmp went to sp - 0x528 on the
 * task's own stack: the ~5% SIGBUS under amplified preemption, with
 * pc == fault address. Measured on Darwin. Linux lays its frame out
 * differently and was not measured; whether it reaches sp - 136 depends
 * on where the xsave area aligns. The alternate stack makes that moot. */
static void sl_rt_install_altstack(void) {
    size_t sz = 65536;
    void *mem = mmap(NULL, sz, PROT_READ | PROT_WRITE,
                     MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (mem == MAP_FAILED) {
        fprintf(stderr, "slang: failed to allocate a signal stack\n");
        exit(1);
    }
    stack_t ss;
    memset(&ss, 0, sizeof(ss));
    ss.ss_sp = mem;
    ss.ss_size = sz;
    if (sigaltstack(&ss, NULL) != 0) {
        fprintf(stderr, "slang: sigaltstack failed\n");
        exit(1);
    }
}

/* What a crash leaves behind. A segfault or bus error used to end the
 * process with nothing on stderr -- the api server's log in #325 was
 * empty -- so these write the signal, the fault address, the pc and, when
 * the address is in the running task's guard page, that a task overflowed
 * its stack; then they restore the default action and return, so the
 * process dies of it exactly as before: same exit status, same core.
 * Only async-signal-safe calls
 * (write, sigaction, raise), on the thread's alternate stack, since a
 * stack overflow leaves no room on the task's own. Not installed under
 * AddressSanitizer, whose handler reports more than this one can. */
static size_t sl_fatal_put(char *buf, size_t n, size_t cap, const char *s) {
    while (*s && n + 1 < cap)
        buf[n++] = *s++;
    return n;
}

static size_t sl_fatal_hex(char *buf, size_t n, size_t cap, uintptr_t v) {
    char d[2 + 2 * sizeof(uintptr_t)];
    int k = 0;
    d[k++] = '0';
    d[k++] = 'x';
    for (int i = (int)(2 * sizeof(uintptr_t)) - 1; i >= 0; i--)
        d[k++] = "0123456789abcdef"[(v >> (4 * i)) & 15];
    for (int i = 0; i < k && n + 1 < cap; i++)
        buf[n++] = d[i];
    return n;
}

/* Where the program's image starts, set once when the handler is
 * installed. A PIE loads at a random address, so a bare pc names nothing
 * once the process is gone; pc minus this is the same in every run and
 * resolves against the binary: `addr2line -fe prog 0xOFF` on Linux,
 * `atos -o prog -l 0x100000000 <0x100000000 + OFF>` on macOS. Printed
 * only for a pc inside the program's own code [text_lo, text_hi): a fault
 * in libc or OpenSSL has no offset in this binary. 0 when unknown. */
static uintptr_t sl_fatal_image_base = 0;
static uintptr_t sl_fatal_text_lo = 0;
static uintptr_t sl_fatal_text_hi = 0;

static int sl_stack_fault_grow(sl_task *t, ucontext_t *uc, uintptr_t addr);

static void sl_fatal_handler(int sig, siginfo_t *si, void *uctx_raw) {
    /* A task running into its stack's guard page: grow the stack and run
       the faulting instruction again. Bare TLS read, as below. */
    if ((sig == SIGSEGV || sig == SIGBUS) &&
        sl_stack_fault_grow(sl_rt_current_task, (ucontext_t *)uctx_raw,
                            (uintptr_t)si->si_addr))
        return;
    char buf[320];
    size_t n = 0, cap = sizeof(buf);
    uintptr_t addr = (uintptr_t)si->si_addr;
    uintptr_t pc = 0;
    ucontext_t *uctx = (ucontext_t *)uctx_raw;
#if defined(__APPLE__) && defined(__x86_64__)
    pc = (uintptr_t)uctx->uc_mcontext->__ss.__rip;
#elif defined(__APPLE__) && defined(__aarch64__)
    pc = (uintptr_t)__darwin_arm_thread_state64_get_pc(uctx->uc_mcontext->__ss);
#elif defined(__linux__) && defined(__x86_64__)
    pc = (uintptr_t)uctx->uc_mcontext.gregs[REG_RIP];
#elif defined(__linux__) && defined(__aarch64__)
    pc = (uintptr_t)uctx->uc_mcontext.pc;
#else
    (void)uctx;
#endif
    const char *name = sig == SIGSEGV ? "SIGSEGV" : sig == SIGBUS ? "SIGBUS"
                     : sig == SIGILL ? "SIGILL" : sig == SIGFPE ? "SIGFPE"
                     : "signal";
    n = sl_fatal_put(buf, n, cap, "slang: fatal ");
    n = sl_fatal_put(buf, n, cap, name);
    n = sl_fatal_put(buf, n, cap, " at address ");
    n = sl_fatal_hex(buf, n, cap, addr);
    n = sl_fatal_put(buf, n, cap, ", pc ");
    n = sl_fatal_hex(buf, n, cap, pc);
    if (sl_fatal_image_base && pc >= sl_fatal_text_lo && pc < sl_fatal_text_hi) {
        n = sl_fatal_put(buf, n, cap, " (image+");
        n = sl_fatal_hex(buf, n, cap, pc - sl_fatal_image_base);
        n = sl_fatal_put(buf, n, cap, ")");
    }
    /* Bare TLS read: a signal handler runs on the faulting thread, on its
       native alternate stack, not as a task that could migrate. */
    sl_task *t = sl_rt_current_task;
    if (t && t->raw_base && t->stack_base && addr >= (uintptr_t)t->raw_base &&
        addr < (uintptr_t)t->stack_base)
        n = sl_fatal_put(buf, n, cap,
                         " -- a task overflowed its stack (the fault is in "
                         "its guard page)");
    buf[n++] = '\n';
    size_t off = 0;
    while (off < n) {
        ssize_t w = write(2, buf + off, n - off);
        if (w <= 0)
            break;
        off += (size_t)w;
    }
    struct sigaction dfl;
    memset(&dfl, 0, sizeof(dfl));
    dfl.sa_handler = SIG_DFL;
    sigemptyset(&dfl.sa_mask);
    sigaction(sig, &dfl, NULL);
    /* Pending until this returns (the signal is masked in its own
       handler), then delivered with the default action: the process dies
       of it whether the fault would repeat or the signal came from kill().
       Testing si_code for SI_USER is not portable: Darwin's is positive. */
    raise(sig);
}

static void sl_rt_install_fatal_handlers(void) {
#if defined(__SANITIZE_ADDRESS__) || defined(SL_TSAN)
    return;
#elif defined(__has_feature)
#if __has_feature(address_sanitizer)
    return;
#endif
#endif
#if defined(__APPLE__)
    unsigned long size = 0;
    uint8_t *text = getsectiondata(&_mh_execute_header, "__TEXT", "__text", &size);
    sl_fatal_image_base = (uintptr_t)&_mh_execute_header;
    sl_fatal_text_lo = (uintptr_t)text;
    sl_fatal_text_hi = text ? (uintptr_t)text + size : 0;
#elif defined(__linux__)
    extern char __executable_start[];
    extern char etext[];
    sl_fatal_image_base = (uintptr_t)__executable_start;
    sl_fatal_text_lo = (uintptr_t)__executable_start;
    sl_fatal_text_hi = (uintptr_t)etext;
#endif
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_sigaction = sl_fatal_handler;
    sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
    sigemptyset(&sa.sa_mask);
    const int sigs[] = { SIGSEGV, SIGBUS, SIGILL, SIGFPE };
    for (size_t i = 0; i < sizeof(sigs) / sizeof(sigs[0]); i++)
        sigaction(sigs[i], &sa, NULL);
}

/* Tier 11 eighth slice, rollout step 3: the real signal handler --
 * replaces step 2's temporary do-nothing placeholder. Transplanted
 * from the validated standalone spike (Tier 11 plan, 'Spike findings'),
 * with all four fixes that spike's own two review passes required:
 * (1) the stack-range veto (is the interrupted sp actually on t's OWN
 * stack? sl_rt_current_task being non-NULL does not by itself prove
 * this -- there is a genuine, if tiny, window between a scheduler
 * assigning sl_rt_current_task = t and the dispatch's own sl_ctx_switch
 * actually running, reproduced directly in the spike as a real crash
 * before this check existed); (2) the trampoline-range veto (never
 * re-preempt the trampoline's own code, independent of
 * preempt_disable_depth -- the spike's own Bug 1, a counter-based
 * bracket alone provably cannot close the release-to-jmp tail); (3) the
 * preempt_disable_depth check itself (never preempt while t holds one
 * of the runtime's own internal locks or is mid-transition); (4) a
 * fresh quantum re-check (don't trust the ticker's possibly-stale
 * snapshot). No locks taken anywhere in this function -- the only
 * risky work (pushing onto the run queue) happens later, in
 * sl_preempt_yield, from ordinary post-sigreturn code, not from
 * signal-handler context at all. */
/* The program's own machine code: generated code and the spliced
 * runtime, everything slangc compiled. The handler preempts only a PC
 * inside it. Shared libraries -- libc, libsystem_malloc, OpenSSL -- take
 * locks the runtime cannot see, and a task suspended inside one leaves
 * the lock held while it sits queued: the next thread to need it blocks
 * for good, and on Darwin the task's eventual unlock from another thread
 * traps (os_unfair_lock checks its owner). Every such call is meant to be
 * bracketed with sl_rt_preempt_disable, but one unbracketed call is
 * enough: sl_arena_chunk_put's free() was one (todo.md, "a task
 * preempted inside free() deadlocked the allocator"). Declining here
 * makes that impossible whatever is bracketed; the ticker just tries
 * again. Go applies the same rule (async preemption only at Go code
 * PCs). Set once by sl_preempt_install_handlers, before the handler can
 * run. */
static int sl_uctx_pc_sp(ucontext_t *uctx, uintptr_t *out_pc,
                         uintptr_t *out_sp) {
#if defined(__APPLE__) && defined(__x86_64__)
    *out_pc = (uintptr_t)uctx->uc_mcontext->__ss.__rip;
    *out_sp = (uintptr_t)uctx->uc_mcontext->__ss.__rsp;
    return 1;
#elif defined(__APPLE__) && defined(__aarch64__)
    *out_pc = (uintptr_t)__darwin_arm_thread_state64_get_pc(
        uctx->uc_mcontext->__ss);
    *out_sp = (uintptr_t)uctx->uc_mcontext->__ss.__sp;
    return 1;
#elif defined(__linux__) && defined(__x86_64__)
    *out_pc = (uintptr_t)uctx->uc_mcontext.gregs[REG_RIP];
    *out_sp = (uintptr_t)uctx->uc_mcontext.gregs[REG_RSP];
    return 1;
#elif defined(__linux__) && defined(__aarch64__)
    *out_pc = (uintptr_t)uctx->uc_mcontext.pc;
    *out_sp = (uintptr_t)uctx->uc_mcontext.sp;
    return 1;
#else
    (void)uctx;
    *out_pc = 0;
    *out_sp = 0;
    return 0;
#endif
}

/* A task's stack grown from the fault its guard page raised (the fatal
 * handler): what sl_task_grower_entry does at a checkpoint, done in the
 * handler instead, so a function needs no check of its own on entry and
 * a recursion grows its stack like a loop does. The handler runs on the
 * thread's alternate stack, with the task stopped at the faulting
 * instruction: the stack is copied to the top of a bigger mapping, every
 * word on it and every saved register that points into the old one is
 * translated, and returning re-runs the instruction on the new stack.
 * Only mmap, munmap and plain memory operations, all safe in a signal
 * handler: the interrupted code may hold any lock, malloc's included.
 *
 * It refuses -- and the fault is fatal, as it always was -- when the
 * fault is not in the current task's guard page, when the task is not
 * running on its own stack, or when another thread can reach into this
 * stack right now (stack_pinned: a channel, mutex or select waiter).
 * Vector registers are not translated: a stack address held only in one
 * would go stale. Not used under ASan or TSan, which install their own
 * handlers (SL_STACK_ENTRY_CHECK checks on entry there instead). */
static uintptr_t sl_sfg_xlate(uintptr_t p, uintptr_t lo, uintptr_t top,
                              uintptr_t ntop) {
    if (p < lo || p >= top)
        return p;
    return ntop - (top - p);
}

static int sl_stack_fault_grow(sl_task *t, ucontext_t *uc, uintptr_t addr) {
    if (!t || !t->raw_base || !t->stack_base)
        return 0;
    uintptr_t raw = (uintptr_t)t->raw_base;
    uintptr_t base = (uintptr_t)t->stack_base;
    size_t old_size = t->stack_size;
    uintptr_t top = base + old_size;
    if (addr < raw || addr >= base)
        return 0;
    uintptr_t pc, sp;
    if (!sl_uctx_pc_sp(uc, &pc, &sp))
        return 0;
    (void)pc;
    if (sp < raw || sp >= top)
        return 0;
    if (atomic_load_explicit(&t->stack_pinned, memory_order_acquire) != 0)
        return 0;
    uintptr_t low = sp < addr ? sp : addr;
    size_t need = (size_t)(top - low) + 2 * (size_t)SL_TASK_GUARD_MARGIN + 65536;
    size_t new_size = old_size * 2;
    while (new_size < need)
        new_size *= 2;
    void *nraw = sl_stack_map(&new_size);
    if (!nraw)
        return 0;
    uintptr_t ntop = (uintptr_t)nraw + sl_stack_page() + new_size;
    uintptr_t ncopy = ntop - old_size;
    memcpy((void *)ncopy, (void *)base, old_size);
    /* From the translated sp, less x86_64's 128-byte red zone, which a
       leaf may be using below it; below the copy is fresh memory. */
    uintptr_t lo = sl_sfg_xlate(sp, raw, top, ntop);
    lo = (lo - 128) & ~(uintptr_t)(sizeof(void *) - 1);
    if (lo < ncopy)
        lo = ncopy;
    for (uintptr_t a = lo; a + sizeof(void *) <= ntop; a += sizeof(void *)) {
        uintptr_t v;
        memcpy(&v, (void *)a, sizeof v);
        uintptr_t nv = sl_sfg_xlate(v, raw, top, ntop);
        if (nv != v)
            memcpy((void *)a, &nv, sizeof nv);
    }
#define SL_SFG(r) ((r) = sl_sfg_xlate((uintptr_t)(r), raw, top, ntop))
#if defined(__APPLE__) && defined(__x86_64__)
    {
        _STRUCT_X86_THREAD_STATE64 *ss = &uc->uc_mcontext->__ss;
        SL_SFG(ss->__rax); SL_SFG(ss->__rbx); SL_SFG(ss->__rcx);
        SL_SFG(ss->__rdx); SL_SFG(ss->__rdi); SL_SFG(ss->__rsi);
        SL_SFG(ss->__rbp); SL_SFG(ss->__rsp); SL_SFG(ss->__r8);
        SL_SFG(ss->__r9); SL_SFG(ss->__r10); SL_SFG(ss->__r11);
        SL_SFG(ss->__r12); SL_SFG(ss->__r13); SL_SFG(ss->__r14);
        SL_SFG(ss->__r15);
    }
#elif defined(__APPLE__) && defined(__aarch64__)
    {
        for (int i = 0; i < 29; i++)
            SL_SFG(uc->uc_mcontext->__ss.__x[i]);
        uintptr_t fp = (uintptr_t)__darwin_arm_thread_state64_get_fp(
            uc->uc_mcontext->__ss);
        uintptr_t nsp = sl_sfg_xlate(sp, raw, top, ntop);
        __darwin_arm_thread_state64_set_fp(uc->uc_mcontext->__ss,
                                           sl_sfg_xlate(fp, raw, top, ntop));
        __darwin_arm_thread_state64_set_sp(uc->uc_mcontext->__ss, nsp);
    }
#elif defined(__linux__) && defined(__x86_64__)
    {
        const int regs[] = { REG_R8, REG_R9, REG_R10, REG_R11, REG_R12,
                             REG_R13, REG_R14, REG_R15, REG_RDI, REG_RSI,
                             REG_RBP, REG_RBX, REG_RDX, REG_RAX, REG_RCX,
                             REG_RSP };
        for (size_t i = 0; i < sizeof(regs) / sizeof(regs[0]); i++)
            SL_SFG(uc->uc_mcontext.gregs[regs[i]]);
    }
#elif defined(__linux__) && defined(__aarch64__)
    {
        for (int i = 0; i < 31; i++)
            SL_SFG(uc->uc_mcontext.regs[i]);
        SL_SFG(uc->uc_mcontext.sp);
    }
#else
    sl_stack_unmap(nraw, new_size);
    return 0;
#endif
#undef SL_SFG
    t->recover = (sl_recover *)sl_sfg_xlate((uintptr_t)t->recover, raw, top, ntop);
    t->uw_top = (sl_uw_frame *)sl_sfg_xlate((uintptr_t)t->uw_top, raw, top, ntop);
    sl_stack_unmap(t->raw_base, old_size);
    t->raw_base = nraw;
    t->stack_base = (void *)(ntop - new_size);
    t->stack_size = new_size;
    t->grows_seen++;
    return 1;
}

static void sl_preempt_text_range_init(void) {
#if defined(__APPLE__)
    unsigned long size = 0;
    uint8_t *p = getsectiondata(&_mh_execute_header, "__TEXT", "__text",
                                &size);
    sl_preempt_text_lo = (uintptr_t)p;
    sl_preempt_text_hi = p ? (uintptr_t)p + size : 0;
#elif defined(__linux__)
    extern char __executable_start[];
    extern char etext[];
    sl_preempt_text_lo = (uintptr_t)__executable_start;
    sl_preempt_text_hi = (uintptr_t)etext;
#endif
}

static void sl_preempt_handler(int sig, siginfo_t *si, void *uctx_raw) {
    (void)sig; (void)si;
    sl_task *t = sl_rt_current_task;
    if (!t) return; /* signal landed on a thread with no active task
        (main's original OS thread before its own task ever dispatches,
        or -- defensively -- the timer/reactor/signal threads, though
        the ticker never targets those) */
    atomic_store_explicit(&t->async_preempt_pending, 0, memory_order_relaxed);
    /* clearing pending unconditionally, before either veto below,
       matters: if it stayed set, the ticker's own dedup check would
       permanently skip this task forever, silently going dormant for
       the rest of the run rather than just missing this one attempt. */
    ucontext_t *uctx = (ucontext_t *)uctx_raw;
    uintptr_t pc0 = 0, sp0 = 0;
    if (!sl_uctx_pc_sp(uctx, &pc0, &sp0))
        return;
    if (sp0 < (uintptr_t)t->stack_base ||
        sp0 >= (uintptr_t)t->stack_base + t->stack_size) {
        return; /* not genuinely running on t's own stack right now --
            see the spike's own Bug 2 (main comment above) for the
            concrete failure this closes */
    }
    if (pc0 < sl_preempt_text_lo || pc0 >= sl_preempt_text_hi)
        return; /* inside a shared library, or the range is unknown --
            see sl_preempt_text_lo */
    if (pc0 >= (uintptr_t)sl_preempt_trampoline_entry &&
        pc0 < (uintptr_t)sl_preempt_trampoline_end) {
        return; /* never re-preempt the trampoline's own code */
    }
    if (sp0 - (uintptr_t)t->stack_base < SL_TASK_GUARD_MARGIN) {
        return; /* Not enough room left below sp for the trampoline's
            own frame. Redirecting here would push 784 bytes of save
            block plus the call chain into sl_preempt_yield ->
            sl_task_yield_now -> sl_ctx_switch off the bottom of this
            task's stack -- and a task stack is an ordinary malloc'd
            block, so that does not fault. It silently overwrites
            whatever the allocator put below it, which under this
            workload is routinely ANOTHER TASK'S STACK, including the
            return address that task will later jump through.

            SL_TASK_GUARD_MARGIN is reused deliberately: it is already
            the number sized against this exact frame, by the hand-tally
            in its own comment. The cooperative checkpoint enforces it
            when a task can see it coming; a signal can land anywhere,
            so the handler has to enforce it too.

            Skipping costs nothing: the ticker retries, and the task is
            shallower at almost every later instant. It is also the only
            safe answer -- the handler cannot grow the stack from a
            signal context.

            HARDENING, NOT A PROVEN FIX. Overflow past stack_base is
            confirmed: a canary zone below every task stack is clobbered
            1-3 times per run, up to 2336 bytes deep -- which is why
            raising SL_TASK_GUARD_MARGIN from 1024 to 2048 did not help,
            the overflow simply goes further than that. This veto closes
            the one overflow source the handler itself controls, and
            measured 3/20 crashing runs against 5/20 without it under
            amplified preemption with 4KB stacks. At n=20 that is not
            distinguishable from noise, so it is recorded as a
            reasonable guard rather than a cure. The remaining overflow
            comes from somewhere else on the deep path and is still
            open; see todo.md. */
    }
    if (atomic_load_explicit(&t->preempt_disable_depth, memory_order_acquire) != 0)
        return;
    if (sl_rt_monotonic_ns() - t->run_start_ns < SL_PREEMPT_QUANTUM_NS)
        return; /* re-validate fresh -- don't trust the ticker's
            possibly-stale snapshot. */
    /* Close the re-entrancy window starting HERE, not at
       sl_task_yield_now's own entry -- too late, leaves the handler-
       return-through-trampoline-prologue stretch unguarded. Decremented
       by the trampoline's own tail (the 'lock decl' against the
       pointer sl_preempt_get_disable_depth_ptr returns), as the last
       possible register-safe instant before its final jmp. */
    atomic_fetch_add_explicit(&t->preempt_disable_depth, 1, memory_order_acq_rel);
    if (sl_sched_stat_enabled())
        atomic_fetch_add_explicit(&sl_sched_stat_preempt_async, 1,
                                  memory_order_relaxed);
    t->async_orig_pc = (void *)pc0;
#if defined(__APPLE__) && defined(__x86_64__)
    uctx->uc_mcontext->__ss.__rip = (uintptr_t)sl_preempt_trampoline_entry;
#elif defined(__APPLE__) && defined(__aarch64__)
    __darwin_arm_thread_state64_set_pc_fptr(uctx->uc_mcontext->__ss,
                                             sl_preempt_trampoline_entry);
#elif defined(__linux__) && defined(__x86_64__)
    uctx->uc_mcontext.gregs[REG_RIP] = (greg_t)(uintptr_t)sl_preempt_trampoline_entry;
#elif defined(__linux__) && defined(__aarch64__)
    uctx->uc_mcontext.pc = (uintptr_t)sl_preempt_trampoline_entry;
#endif
}

/* 1 if the task on pool slot `slot` is inside a preempt bracket, or the
 * slot is busy finishing a switch (its worker is on its native stack and
 * the handler would refuse): sl_gc_stw_sync holds its stop signal back
 * either way and retries at the next resend. trylock, not lock: the
 * worker holds the slot across sl_worker_after_switch, and the collector
 * must never wait on a mutator's lock. Under the lock for the same
 * use-after-free the ticker's comment below describes. */
static int sl_pool_slot_in_bracket(int slot) {
    pthread_mutex_t *slot_mu = &sl_pool_slots[slot].mu;
    if (pthread_mutex_trylock(slot_mu) != 0)
        return 1;
    sl_task *t = atomic_load_explicit(&sl_pool_slots[slot].cur, memory_order_acquire);
    int in = t && atomic_load_explicit(&t->preempt_disable_depth,
                                       memory_order_acquire) != 0;
    pthread_mutex_unlock(slot_mu);
    return in;
}

/* Ticker thread: mirrors sl_time_thread/sl_reactor_thread/
 * sl_sig_thread's own dedicated-pthread shape. Every 2ms, for each
 * occupied slot whose run_start_ns looks past SL_PREEMPT_QUANTUM_NS
 * (cooperative v1's existing tunable, runtime_core.c -- reused, not
 * duplicated) AND sl_global_runq_count > 0 (the same 'is anyone
 * actually waiting' gate sl_rt_maybe_yield already uses), sends
 * SIGUSR1 to that slot's tid, once per outstanding attempt
 * (async_preempt_pending dedups). Never registered with the GC --
 * same reasoning as sl_reactor_thread's own (pkg_net/runtime_net.c):
 * it never drives a task and never touches a GC-scanned field, only
 * plain atomics on sl_pool_slots and sl_task.async_preempt_pending/
 * run_start_ns. */
/* ---- task dumps, SIGQUIT handler, and built-in CPU profiler ---- */

typedef struct {
    unsigned long long id;
    int state; /* 0 = running, 1 = runnable, 2 = parked */
    int worker;
    const char *wait_reason;
    const char *spawn_at;
} sl_task_snap;

static void sl_task_snap_push(sl_task_snap **arr, size_t *n, size_t *cap,
                              sl_task_snap s) {
    if (*n == *cap) {
        size_t ncap = *cap ? *cap * 2 : 128;
        sl_task_snap *na = (sl_task_snap *)realloc(*arr, ncap * sizeof(*na));
        if (!na) return;
        *arr = na;
        *cap = ncap;
    }
    (*arr)[(*n)++] = s;
}

static void sl_rt_format_tasks(char **out_buf, size_t *out_len) {
    size_t cap = 128, n = 0;
    sl_task_snap *snaps = (sl_task_snap *)malloc(cap * sizeof(*snaps));
    size_t n_running = 0, n_runnable = 0, n_parked = 0;
    if (snaps) {
        for (int i = 0; i <= SL_POOL_MAIN_SLOT; i++) {
            if (i >= sl_pool_nworkers && i < SL_POOL_MAIN_SLOT)
                continue;
            pthread_mutex_lock(&sl_pool_slots[i].mu);
            sl_task *t = atomic_load_explicit(&sl_pool_slots[i].cur,
                                              memory_order_acquire);
            if (t) {
                sl_task_snap s;
                s.id = t->task_id;
                s.state = 0;
                s.worker = i;
                s.wait_reason = NULL;
                s.spawn_at = t->spawn_at ? t->spawn_at : "<task>";
                sl_task_snap_push(&snaps, &n, &cap, s);
                n_running++;
            }
            pthread_mutex_unlock(&sl_pool_slots[i].mu);
        }
        for (int s = 0; s < SL_RUNQ_STRIPES; s++) {
            pthread_mutex_lock(&sl_runq_stripes[s].mu);
            for (sl_task *t = sl_runq_stripes[s].head; t; t = t->runq_link) {
                sl_task_snap sn;
                sn.id = t->task_id;
                sn.state = 1;
                sn.worker = -1;
                sn.wait_reason = NULL;
                sn.spawn_at = t->spawn_at ? t->spawn_at : "<task>";
                sl_task_snap_push(&snaps, &n, &cap, sn);
                n_runnable++;
            }
            pthread_mutex_unlock(&sl_runq_stripes[s].mu);
        }
        for (int s = 0; s < SL_PARKED_SHARDS; s++) {
            pthread_mutex_lock(&sl_parked[s].mu);
            for (sl_task *t = sl_parked[s].head; t; t = t->parked_next) {
                sl_task_snap sn;
                const char *wr = sl_task_get_wait(t);
                sn.id = t->task_id;
                sn.state = 2;
                sn.worker = -1;
                sn.wait_reason = wr ? wr : "parked";
                sn.spawn_at = t->spawn_at ? t->spawn_at : "<task>";
                sl_task_snap_push(&snaps, &n, &cap, sn);
                n_parked++;
            }
            pthread_mutex_unlock(&sl_parked[s].mu);
        }
    }

    sl_pbuf b = {0};
    sl_pbuf_printf(
        &b,
        "# tasks: %zu (running=%zu, runnable=%zu, parked=%zu, workers=%ld)\n",
        n, n_running, n_runnable, n_parked, sl_pool_nworkers);
    for (size_t i = 0; i < n; i++) {
        const sl_task_snap *s = &snaps[i];
        if (s->state == 0) {
            if (s->worker == SL_POOL_MAIN_SLOT)
                sl_pbuf_printf(&b, "task #%llu [running on main] %s\n",
                               s->id, s->spawn_at);
            else
                sl_pbuf_printf(&b, "task #%llu [running on worker %d] %s\n",
                               s->id, s->worker, s->spawn_at);
        } else if (s->state == 1) {
            sl_pbuf_printf(&b, "task #%llu [runnable] %s\n",
                           s->id, s->spawn_at);
        } else {
            sl_pbuf_printf(&b, "task #%llu [parked: %s] %s\n",
                           s->id, s->wait_reason, s->spawn_at);
        }
    }
    free(snaps);
    *out_buf = b.data;
    *out_len = b.len;
}

static void sl_rt_dump_tasks_to_fd(int fd) {
    char *buf = NULL;
    size_t len = 0;
    sl_rt_format_tasks(&buf, &len);
    if (!buf) return;
    size_t off = 0;
    while (off < len) {
        ssize_t w = write(fd, buf + off, len - off);
        if (w < 0) {
            if (errno == EINTR) continue;
            break;
        }
        off += (size_t)w;
    }
    free(buf);
}

static _Atomic int sl_sigquit_pending = 0;

static void sl_sigquit_handler(int sig) {
    (void)sig;
    atomic_store_explicit(&sl_sigquit_pending, 1, memory_order_release);
}

static void sl_sigquit_install(void) {
#if defined(__SANITIZE_ADDRESS__) || defined(SL_TSAN)
    return;
#elif defined(__has_feature)
#if __has_feature(address_sanitizer)
    return;
#endif
#endif
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = sl_sigquit_handler;
    sa.sa_flags = SA_RESTART;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGQUIT, &sa, NULL);
}

#define SL_PROF_RING_MAX 8192

typedef struct {
    uintptr_t pc;
    const char *spawn_at;
} sl_prof_sample;

typedef struct {
    const char *name;
    const char *loc;
    const char *spawn_at;
    size_t count;
} sl_prof_bucket;

static sl_prof_sample sl_prof_ring[SL_PROF_RING_MAX];
static _Atomic size_t sl_prof_ring_n = 0;
static _Atomic int sl_prof_active = 0;
static pthread_mutex_t sl_prof_cpu_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_once_t sl_prof_sig_once = PTHREAD_ONCE_INIT;

static void sl_prof_sig_handler(int sig, siginfo_t *si, void *uctx_raw) {
    (void)sig; (void)si;
    if (!atomic_load_explicit(&sl_prof_active, memory_order_acquire))
        return;
    uintptr_t pc = 0, sp = 0;
    sl_uctx_pc_sp((ucontext_t *)uctx_raw, &pc, &sp);
    size_t idx = atomic_fetch_add_explicit(&sl_prof_ring_n, 1,
                                           memory_order_relaxed);
    if (idx < SL_PROF_RING_MAX) {
        sl_task *t = sl_rt_current_task;
        const char *sa = (t && t != &sl_rt_task_storage) ? t->spawn_at : NULL;
        sl_prof_ring[idx].pc = pc;
        sl_prof_ring[idx].spawn_at = sa;
    }
}

static void sl_prof_sig_init(void) {
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_sigaction = sl_prof_sig_handler;
    sa.sa_flags = SA_SIGINFO | SA_ONSTACK | SA_RESTART;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGPROF, &sa, NULL);
}

static int sl_prof_bucket_cmp(const void *a, const void *b) {
    size_t x = ((const sl_prof_bucket *)a)->count;
    size_t y = ((const sl_prof_bucket *)b)->count;
    return (x < y) - (x > y);
}

static void sl_prof_cpu_sample(long long duration_ms, char **out_buf,
                               size_t *out_len) {
    if (duration_ms < 10) duration_ms = 10;
    if (duration_ms > 60000) duration_ms = 60000;
#if defined(__SANITIZE_ADDRESS__) || defined(SL_TSAN)
    sl_pbuf b = {0};
    sl_pbuf_printf(&b, "# cpu profile: unavailable under sanitizer\n");
    *out_buf = b.data;
    *out_len = b.len;
    return;
#else
    pthread_mutex_lock(&sl_prof_cpu_mu);
    pthread_once(&sl_prof_sig_once, sl_prof_sig_init);
    atomic_store_explicit(&sl_prof_ring_n, 0, memory_order_relaxed);
    atomic_store_explicit(&sl_prof_active, 1, memory_order_release);

    pthread_t self = pthread_self();
    long long end_ns = sl_rt_monotonic_ns() + duration_ms * 1000000LL;
    struct timespec step = {0, 10000000L}; /* 10 ms = 100 Hz */
    while (sl_rt_monotonic_ns() < end_ns) {
        for (int i = 0; i <= SL_POOL_MAIN_SLOT; i++) {
            if (i >= sl_pool_nworkers && i < SL_POOL_MAIN_SLOT)
                continue;
            pthread_mutex_t *slot_mu = &sl_pool_slots[i].mu;
            pthread_mutex_lock(slot_mu);
            sl_task *cur = atomic_load_explicit(&sl_pool_slots[i].cur,
                                                memory_order_acquire);
            pthread_t tid = atomic_load_explicit(&sl_pool_slots[i].tid,
                                                 memory_order_acquire);
            pthread_mutex_unlock(slot_mu);
            if (cur && !pthread_equal(tid, self))
                pthread_kill(tid, SIGPROF);
        }
        nanosleep(&step, NULL);
    }

    atomic_store_explicit(&sl_prof_active, 0, memory_order_release);
    size_t raw_n = atomic_load_explicit(&sl_prof_ring_n, memory_order_acquire);
    if (raw_n > SL_PROF_RING_MAX) raw_n = SL_PROF_RING_MAX;

    sl_prof_bucket *buckets = (sl_prof_bucket *)calloc(
        raw_n ? raw_n : 1, sizeof(*buckets));
    size_t nb = 0;
    if (buckets) {
        for (size_t i = 0; i < raw_n; i++) {
            const char *name = NULL, *loc = NULL;
            sl_prof_lookup_pc(sl_prof_ring[i].pc, &name, &loc);
            const char *sa = sl_prof_ring[i].spawn_at
                                 ? sl_prof_ring[i].spawn_at
                                 : "main";
            size_t found = nb;
            for (size_t j = 0; j < nb; j++) {
                if (buckets[j].name == name && buckets[j].loc == loc &&
                    buckets[j].spawn_at == sa) {
                    found = j;
                    break;
                }
            }
            if (found == nb) {
                buckets[nb].name = name;
                buckets[nb].loc = loc;
                buckets[nb].spawn_at = sa;
                buckets[nb].count = 1;
                nb++;
            } else {
                buckets[found].count++;
            }
        }
        if (nb > 1)
            qsort(buckets, nb, sizeof(*buckets), sl_prof_bucket_cmp);
    }
    pthread_mutex_unlock(&sl_prof_cpu_mu);

    sl_pbuf b = {0};
    sl_pbuf_printf(&b, "# cpu profile: %lldms, %zu samples (100 Hz)\n",
                   duration_ms, raw_n);
    for (size_t i = 0; i < nb; i++) {
        double pct = raw_n ? (100.0 * (double)buckets[i].count / (double)raw_n)
                           : 0.0;
        sl_pbuf_printf(&b, "%.1f%%  %zu  %s (%s) [task %s]\n", pct,
                       buckets[i].count, buckets[i].name, buckets[i].loc,
                       buckets[i].spawn_at);
    }
    free(buckets);
    *out_buf = b.data;
    *out_len = b.len;
#endif
}

static void *sl_preempt_ticker_thread(void *arg) {
    (void)arg;
    for (;;) {
        long long tick = sl_preempt_tick_ns();
        struct timespec interval;
        interval.tv_sec = (time_t)(tick / 1000000000LL);
        interval.tv_nsec = (long)(tick % 1000000000LL);
        nanosleep(&interval, NULL);
        if (atomic_exchange_explicit(&sl_sigquit_pending, 0,
                                     memory_order_acq_rel)) {
            sl_rt_dump_tasks_to_fd(STDERR_FILENO);
            if (getenv("SLANG_SIGQUIT_EXIT"))
                _exit(0);
        }
        if (sl_rt_tick_hook)
            sl_rt_tick_hook();
        if (atomic_load_explicit(&sl_global_runq_count, memory_order_relaxed) == 0)
            continue;
        long long now = sl_rt_monotonic_ns();
        for (int i = 0; i < SL_POOL_MAX_WORKERS; i++) {
            /* Tier 11 eighth slice: held across the read of .cur AND
             * every dereference of the sl_task it names -- see
             * the slot mutex comment above for the use-after-free
             * this closes (a completing task's own sl_task_release, racing this
             * exact read-then-dereference sequence, not just a plain
             * non-NULL check). Released before pthread_kill: that's a
             * syscall, and by this point every field this loop needed
             * has already been safely read (tid included) -- nothing
             * left to protect. */
            pthread_mutex_t *slot_mu = &sl_pool_slots[i].mu;
            pthread_mutex_lock(slot_mu);
            sl_task *t = atomic_load_explicit(&sl_pool_slots[i].cur, memory_order_acquire);
            if (!t) { pthread_mutex_unlock(slot_mu); continue; }
            if (now - t->run_start_ns < SL_PREEMPT_QUANTUM_NS) {
                pthread_mutex_unlock(slot_mu);
                continue;
            }
            if (atomic_load_explicit(&t->async_preempt_pending, memory_order_relaxed)) {
                pthread_mutex_unlock(slot_mu);
                continue;
            }
            /* Inside a preempt bracket the handler only returns (it vetoes
             * on preempt_disable_depth), so the signal cannot preempt --
             * but it still interrupts whatever native call the bracket
             * guards. On macOS a SIGUSR1 landing in a pthread_rwlock wait
             * inside OpenSSL lost the wakeup: concurrent first RSA-OAEP
             * calls hung in 4 of 200 runs with signals, none with them
             * rare (tests/crypto_oaep_task). Skip the task this tick; the
             * next tick finds it out of the bracket and preempts it then. */
            if (atomic_load_explicit(&t->preempt_disable_depth, memory_order_acquire) != 0) {
                pthread_mutex_unlock(slot_mu);
                continue;
            }
            atomic_store_explicit(&t->async_preempt_pending, 1, memory_order_relaxed);
            pthread_t tid = atomic_load_explicit(&sl_pool_slots[i].tid, memory_order_acquire);
            pthread_mutex_unlock(slot_mu);
            pthread_kill(tid, SIGUSR1);
        }
    }
    return NULL;
}

/* Split from sl_preempt_ticker_start so tests/runtime/test_preempt.c can
 * install the real disposition without starting the ticker. */
static void sl_preempt_install_handlers(void) {
    sl_preempt_text_range_init();
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    /* SA_SIGINFO for the ucontext_t access the handler needs to read/
       rewrite an interrupted task's saved PC. SA_ONSTACK on every
       architecture: the handler itself is short, but the kernel's frame
       for it must never land on a task stack -- see
       sl_rt_install_altstack for the SIGBUS that did. The trampoline
       that does the real work still runs later, as ordinary code, after
       a genuine sigreturn, on the task's own stack. */
    sa.sa_sigaction = sl_preempt_handler;
    /* SA_RESTART: a collection signals any thread slow to ack, which may
       be inside a syscall it is not marked blocked for (a write, an
       mmap); restart it rather than fail it with EINTR. */
    sa.sa_flags = SA_SIGINFO | SA_ONSTACK | SA_RESTART;
    sigemptyset(&sa.sa_mask);
#if defined(__aarch64__)
    /* Each arm64 handler masks the other: the resume handler's release
       of preempt_disable_depth must not be interleaved with a new
       preemption before sigreturn completes. */
    sigaddset(&sa.sa_mask, SIGUSR2);
#endif
    if (sigaction(SIGUSR1, &sa, NULL) != 0) {
        fprintf(stderr, "slang: failed to install preempt handler\n");
        exit(1);
    }
#if defined(__aarch64__)
    struct sigaction ra;
    memset(&ra, 0, sizeof(ra));
    ra.sa_sigaction = sl_preempt_resume_handler;
    ra.sa_flags = SA_SIGINFO | SA_ONSTACK;
    sigemptyset(&ra.sa_mask);
    sigaddset(&ra.sa_mask, SIGUSR1);
    if (sigaction(SIGUSR2, &ra, NULL) != 0) {
        fprintf(stderr, "slang: failed to install preempt resume handler\n");
        exit(1);
    }
#endif
}

static void sl_preempt_ticker_start(void) {
#ifdef SL_TSAN
    return;
#endif
    sl_preempt_install_handlers();
    pthread_t th;
    if (sl_rt_thread_spawn(&th, sl_preempt_ticker_thread, NULL) != 0) {
        fprintf(stderr, "slang: failed to start preempt ticker\n");
        exit(1);
    }
}

/* Called once, from main(), before any user code (which might 'spawn')
 * starts running. Sizes the pool via sysconf(_SC_NPROCESSORS_ONLN).
 * getaddrinfo runs on a dedicated thread and parks the caller, so
 * the old floor of 8 is gone.
 *
 * Tier 11 sixth slice: no longer takes a block_signals parameter --
 * SIGTERM/SIGINT are now blocked exactly ONCE, at the very top of
 * main() (program.c), before any thread (including this pool's own
 * workers) is ever created, so every subsequently-created thread
 * inherits the blocked mask automatically via normal pthread_create
 * semantics. Only the dedicated signal thread (pkg_proc/runtime.c)
 * ever has these signals unblocked, via its own sigwait() call --
 * replaces the old 'exactly one thread stays unblocked' scheme
 * entirely, see that file's own comments. */
#if defined(__linux__)
#include <fcntl.h>
#include <limits.h>

/* Reads at most cap - 1 bytes of path into buf, NUL-terminated; the
    count, or -1 when it cannot be read. No allocation: this runs before
    the pool exists. */
static long sl_read_small(const char *path, char *buf, size_t cap) {
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0)
        return -1;
    size_t n = 0;
    while (n + 1 < cap) {
        ssize_t r = read(fd, buf + n, cap - 1 - n);
        if (r < 0) {
            if (errno == EINTR)
                continue;
            close(fd);
            return -1;
        }
        if (r == 0)
            break;
        n += (size_t)r;
    }
    close(fd);
    buf[n] = '\0';
    return (long)n;
}

/* A run of decimal digits at *p, advancing past it; -1 if there is none
    or it would overflow. */
static long long sl_parse_digits(const char **p) {
    const char *s = *p;
    if (*s < '0' || *s > '9')
        return -1;
    long long v = 0;
    while (*s >= '0' && *s <= '9') {
        if (v > (LLONG_MAX - 9) / 10)
            return -1;
        v = v * 10 + (*s - '0');
        s++;
    }
    *p = s;
    return v;
}

/* Whole CPUs, rounded up, that a quota of `quota` per `period` allows;
    0 for no limit. */
static long sl_cpus_of(long long quota, long long period) {
    if (quota <= 0 || period <= 0)
        return 0;
    long long c = quota / period + (quota % period != 0);
    return c > LONG_MAX ? 0 : (long)c;
}

/* The smaller of two limits where 0 means none. */
static long sl_min_limit(long a, long b) {
    if (a == 0)
        return b;
    if (b == 0)
        return a;
    return a < b ? a : b;
}

/* The tightest CPU limit on dir and each ancestor up to root, read by
    `level` from each: a container's own cgroup and the pod or slice
    around it can each carry one. */
static long sl_cgroup_walk(const char *root, const char *path,
                           long (*level)(const char *dir)) {
    char dir[4096];
    size_t rl = strlen(root);
    if (strstr(path, "/..") || path[0] != '/')
        return 0;
    if (snprintf(dir, sizeof(dir), "%s%s", root, path) >= (int)sizeof(dir))
        return 0;
    size_t len = strlen(dir);
    while (len > rl && dir[len - 1] == '/')
        dir[--len] = '\0';
    long best = 0;
    for (;;) {
        best = sl_min_limit(best, level(dir));
        if (len <= rl)
            break;
        while (len > rl && dir[len - 1] != '/')
            len--;
        if (len > rl)
            len--; /* the slash */
        dir[len] = '\0';
    }
    return best;
}

/* cgroup v2: "max <period>" or "<quota> <period>" in cpu.max. */
static long sl_cgroup2_level(const char *dir) {
    char path[4200], buf[128];
    if (snprintf(path, sizeof(path), "%s/cpu.max", dir) >= (int)sizeof(path))
        return 0;
    if (sl_read_small(path, buf, sizeof(buf)) <= 0)
        return 0;
    const char *p = buf;
    long long quota = sl_parse_digits(&p);
    if (quota < 0 || *p != ' ')
        return 0; /* "max", or not a number */
    p++;
    return sl_cpus_of(quota, sl_parse_digits(&p));
}

/* cgroup v1: cpu.cfs_quota_us (-1 when unlimited) over cpu.cfs_period_us. */
static long sl_cgroup1_level(const char *dir) {
    char path[4200], buf[64];
    const char *p;
    if (snprintf(path, sizeof(path), "%s/cpu.cfs_quota_us", dir) >=
        (int)sizeof(path))
        return 0;
    if (sl_read_small(path, buf, sizeof(buf)) <= 0)
        return 0;
    p = buf;
    long long quota = sl_parse_digits(&p); /* "-1" parses as none */
    if (snprintf(path, sizeof(path), "%s/cpu.cfs_period_us", dir) >=
        (int)sizeof(path))
        return 0;
    if (sl_read_small(path, buf, sizeof(buf)) <= 0)
        return 0;
    p = buf;
    return sl_cpus_of(quota, sl_parse_digits(&p));
}

/* Whether a v1 controller list ("cpu,cpuacct") names the cpu controller. */
static int sl_lists_cpu(const char *list, size_t n) {
    size_t i = 0;
    while (i < n) {
        size_t j = i;
        while (j < n && list[j] != ',')
            j++;
        if (j - i == 3 && memcmp(list + i, "cpu", 3) == 0)
            return 1;
        i = j + 1;
    }
    return 0;
}

/* Whole CPUs the process's cgroup CPU quota allows, rounded up; 0 for
    none or anything unreadable. sched_getaffinity sees a cpuset but not
    a quota, so `docker --cpus 2`, or a Kubernetes CPU limit, on a
    32-core node otherwise starts 32 workers that share two CPUs' worth
    of time and are throttled mid-request. Read once, at start.
    SLANG_TEST_CGROUP_PROC and SLANG_TEST_CGROUP_FS replace
    /proc/self/cgroup and /sys/fs/cgroup for tests/run_tests.sh. */
static long sl_cgroup_cpu_limit(void) {
    const char *proc = getenv("SLANG_TEST_CGROUP_PROC");
    const char *fs = getenv("SLANG_TEST_CGROUP_FS");
    if (!proc || !proc[0])
        proc = "/proc/self/cgroup";
    if (!fs || !fs[0])
        fs = "/sys/fs/cgroup";
    char buf[8192];
    long n = sl_read_small(proc, buf, sizeof(buf));
    if (n <= 0)
        return 0;
    if ((size_t)n == sizeof(buf) - 1) {
        /* a truncated last line could name the wrong cgroup */
        char *nl = strrchr(buf, '\n');
        if (!nl)
            return 0;
        nl[1] = '\0';
    }
    const char *v2 = NULL;
    char *line = buf;
    while (*line) {
        char *end = strchr(line, '\n');
        if (end)
            *end = '\0';
        char *c1 = strchr(line, ':');
        char *c2 = c1 ? strchr(c1 + 1, ':') : NULL;
        if (c2) {
            if (c2 == c1 + 1 && strncmp(line, "0:", 2) == 0) {
                v2 = c2 + 1;
            } else if (sl_lists_cpu(c1 + 1, (size_t)(c2 - c1 - 1))) {
                /* v1 cpu controller (hybrid hosts too): its mount */
                static const char *const mounts[] = {
                    "/cpu,cpuacct", "/cpuacct,cpu", "/cpu"};
                char root[4096];
                for (size_t i = 0; i < sizeof(mounts) / sizeof(mounts[0]);
                     i++) {
                    if (snprintf(root, sizeof(root), "%s%s", fs,
                                 mounts[i]) >= (int)sizeof(root))
                        continue;
                    if (access(root, F_OK) == 0)
                        return sl_cgroup_walk(root, c2 + 1,
                                              sl_cgroup1_level);
                }
                return 0;
            }
        }
        if (!end)
            break;
        line = end + 1;
    }
    return v2 ? sl_cgroup_walk(fs, v2, sl_cgroup2_level) : 0;
}
#endif

SL_API void sl_pool_start(void) {
    /* Writing to a socket whose peer has hung up raises SIGPIPE, and the
     * default disposition is to KILL THE PROCESS. For a server that is
     * catastrophic and routine at once: a client closing a browser tab
     * mid-response takes down every other connection with it, because
     * one signal ends the whole process and every green task in it.
     *
     * Ignoring it turns the same event into what the error model
     * already expects -- send() returns -1 with EPIPE, which
     * sl_net_send and sl_link_send surface as an ordinary err the
     * caller can handle. That is the standard arrangement (Go, nginx
     * and libcurl all do exactly this); the alternatives, per-socket
     * SO_NOSIGPIPE on macOS or per-call MSG_NOSIGNAL on Linux, are
     * platform-split and easy to miss on a new call site.
     *
     * Set here, in the one function every slang program runs before any
     * task starts, and before the workers below exist -- signal
     * dispositions are process-wide, so doing it first means no worker
     * can ever race a write against it. */
    /* Before any worker exists, so the async trampoline's own read
     * of the flag can never race the write. */
    sl_cpu_detect();

    signal(SIGPIPE, SIG_IGN);
    sl_preempt_text_range_init();
    sl_rt_install_fatal_handlers();
    sl_sigquit_install();
    /* the main thread runs tasks too (sl_worker_run_loop(-1)) */
    sl_rt_install_altstack();

    /* One worker per core the process may actually run on. Online cores
     * are the fallback, but under taskset or a container cpuset they
     * overcount: a server pinned to 4 of 32 cores would start 32 workers
     * contending for 4 cores. A cgroup CPU quota lowers it further,
     * rounded up and to no fewer than 2 (Go 1.25's GOMAXPROCS rule: a
     * quota of half a CPU still gets a second worker, so one throttled
     * worker cannot stall everything). SLANG_WORKERS overrides all. */
    long n = sysconf(_SC_NPROCESSORS_ONLN);
#if defined(__linux__)
    {
        cpu_set_t set;
        CPU_ZERO(&set);
        if (sched_getaffinity(0, sizeof(set), &set) == 0 && CPU_COUNT(&set) > 0)
            n = CPU_COUNT(&set);
        long quota = sl_cgroup_cpu_limit();
        if (quota > 0) {
            if (quota < 2)
                quota = 2;
            if (quota < n)
                n = quota;
        }
    }
#endif
    {
        const char *w = getenv("SLANG_WORKERS");
        long v = w ? strtol(w, NULL, 10) : 0;
        if (v > 0) n = v;
    }
    if (n < 1) n = 1;
    if (n > SL_POOL_MAX_WORKERS) n = SL_POOL_MAX_WORKERS;

    /* The ticker locks every slot's mutex, used or not; main's too. */
    for (int i = 0; i <= SL_POOL_MAIN_SLOT; i++)
        pthread_mutex_init(&sl_pool_slots[i].mu, NULL);
    atomic_store_explicit(&sl_pool_slots[SL_POOL_MAIN_SLOT].tid,
                          pthread_self(), memory_order_release);

    /* Before any worker starts: thieves scan slots [0, n) and main's. */
    sl_pool_nworkers = n;
    /* This is main's own thread, which runs main's task and later joins
     * the pool (sl_worker_run_loop(-1)); its runnext slot is the last. */
    sl_rt_runnext_idx = SL_RUNNEXT_SLOTS - 1;

    for (long i = 0; i < n; i++) {
        if (sl_rt_thread_spawn(&sl_pool_workers[i], sl_worker_loop,
                                (void *)(intptr_t)i) != 0) {
            fprintf(stderr, "slang: failed to start worker pool\n");
            exit(1);
        }
    }
    sl_preempt_ticker_start();
}

