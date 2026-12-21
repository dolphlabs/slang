#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#define _XOPEN_SOURCE 700
#define _DARWIN_C_SOURCE
#include <stdio.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>   /* sl_str_parse_f64 (sl_containers.c) checks ERANGE */
#include <sys/mman.h> /* task stacks are mapped with a guard page */
#include <stdbool.h>
#include <stdint.h>
#include <stdatomic.h>
#include <pthread.h>
#include <signal.h>
#include <stddef.h> /* offsetof, for the arm64 preemption frame asserts */
#include <ucontext.h>
#include <unistd.h>
#include <sys/socket.h> /* shutdown(), for a split link (sl_link_free) */
#include <time.h>
#if defined(__APPLE__)
#include <mach/mach_time.h>
#endif

/* The sanitizer switches change sl_task's layout, so a split --dev build's
 * units must see them as the runtime does: they go in the common header. */
/* SL_DEV_DECL_BEGIN */
#if defined(__SANITIZE_THREAD__) || defined(SL_RACE_BUILD)
#define SL_TSAN 1
#elif defined(__has_feature)
#if __has_feature(thread_sanitizer)
#define SL_TSAN 1
#endif
#endif
/* AddressSanitizer: told about every green-task stack switch below
 * (SL_ASAN_*), or it checks accesses against the wrong stack's bounds. */
#if defined(__SANITIZE_ADDRESS__)
#define SL_ASAN 1
#elif defined(__has_feature)
#if __has_feature(address_sanitizer)
#define SL_ASAN 1
#endif
#endif
#ifdef SL_ASAN
#include <sanitizer/common_interface_defs.h>
#endif

#ifdef SL_TSAN
#include <sanitizer/tsan_interface.h>
#define SL_NO_TSAN __attribute__((no_sanitize("thread")))
#else
#define SL_NO_TSAN
#endif
/* SL_DEV_DECL_END */

#ifndef SL_API
#define SL_API static
#endif
#ifndef SL_API_DECL
#define SL_API_DECL static
#endif
#ifndef SL_API_INLINE
#define SL_API_INLINE static inline
#endif
#ifndef SL_API_ALWAYS_INLINE
#define SL_API_ALWAYS_INLINE __attribute__((always_inline)) static inline
#endif

/* ---- slang runtime ---- */

/* number of 'spawn'ed tasks currently running -- incremented right
 * before pthread_create, decremented once the task's function
 * returns OR (via sl_rt_error below) panics; proc.active_tasks()
 * reads this so a shutting-down program can wait out in-flight
 * work instead of dropping it. Maintained unconditionally whenever
 * 'spawn' is used, whether or not the program imports 'proc'. */
static atomic_llong sl_rt_active_spawns = 0;

/* Spawned tasks parked in proc.wait_idle(). A spawned task is itself in
 * sl_rt_active_spawns, so "idle" for it means "nothing running but the
 * tasks that are waiting for idle" -- otherwise a task that waits (every
 * test under `slangc test`, which runs each test in a spawned task)
 * waits for itself forever. The main task is never counted, so a main
 * program sees exactly the old behaviour. */
static atomic_llong sl_rt_idle_spawned_waiters = 0;

static pthread_mutex_t sl_rt_idle_mu = PTHREAD_MUTEX_INITIALIZER;
static void sl_rt_idle_notify(void);

SL_API void sl_rt_active_spawns_inc(void) {
    atomic_fetch_add(&sl_rt_active_spawns, 1);
}

SL_API void sl_rt_active_spawns_dec(void) {
    long long left = atomic_fetch_sub(&sl_rt_active_spawns, 1) - 1;
    if (left <= atomic_load(&sl_rt_idle_spawned_waiters))
        sl_rt_idle_notify();
}

#define SL_RT_OS_STACK 262144

static int sl_rt_thread_spawn(pthread_t *th, void *(*fn)(void *), void *arg) {
    pthread_attr_t attr;
    if (pthread_attr_init(&attr) != 0)
        return -1;
    size_t sz = SL_RT_OS_STACK;
#ifdef PTHREAD_STACK_MIN
    if (sz < (size_t)PTHREAD_STACK_MIN)
        sz = (size_t)PTHREAD_STACK_MIN;
#endif
    if (pthread_attr_setstacksize(&attr, sz) != 0) {
        pthread_attr_destroy(&attr);
        return -1;
    }
    int rc = pthread_create(th, &attr, fn, arg);
    pthread_attr_destroy(&attr);
    return rc;
}

/* Tier 11 sixth slice: set by the dedicated signal thread
 * (pkg_proc/runtime.c, only exists if 'proc' is imported) once a
 * real SIGTERM/SIGINT arrives via sigwait(); read by
 * proc.shutdown_requested() and by the reactor's own park loop
 * (pkg_net/runtime_net.c) to abort accept/recv/dial waits. Defined
 * here, unconditionally, rather than in pkg_proc/runtime.c where it
 * conceptually belongs, for the same ordering reason as everything
 * else in this array: pkg_net's own runtime is emitted BEFORE
 * pkg_proc's (see emit_native_runtime, program.c), so a program
 * importing 'net' without 'proc' still needs this symbol to exist
 * at NET_RUNTIME's own emission point -- it simply never becomes 1
 * in that case, since only the signal thread ever sets it, and that
 * thread only exists when 'proc' is imported. A real _Atomic int,
 * not the old volatile sig_atomic_t: that type was only required
 * because the flag used to be touched from inside an actual
 * async-signal-handler context (sigaction-based); sigwait()-based
 * delivery runs as ordinary code in a normal thread, so no
 * async-signal-safety constraint applies here anymore. */
static _Atomic int sl_rt_shutdown_flag = 0;

/* Tier 11 sixth slice: a single, always-defined hook the signal
 * thread calls unconditionally (checking for NULL) on shutdown, so
 * it can nudge whichever parking primitives need an early wake --
 * today only the reactor (pkg_net/runtime_net.c, which sets this to
 * its own nudge function in sl_reactor_start if 'net' is imported).
 * A program can import 'proc' without 'net' at all, in which case
 * pkg_net's own symbols are never emitted -- the signal thread
 * cannot reference them directly without a compile error in that
 * case, hence this indirection instead of a direct call. */
static void (*sl_rt_shutdown_hook)(void) = NULL;
static void (*sl_rt_io_kick_hook)(void) = NULL;
/* sl_net.c's worker polling (sl_net_worker_poll), when the program uses
 * the network and the platform has epoll: an idle worker's turn at the
 * reactor -- blocking, or just a look (block = 0) -- and the wakeup for
 * one asleep in it when work is queued. */
static int (*sl_rt_netpoll_hook)(int block) = NULL;
static void (*sl_rt_netpoll_break_hook)(void) = NULL;
/* Set once by the reactor's start, after the workers are already running,
 * and read by every worker on every idle turn: atomics, release on the
 * store and acquire on the load, so a worker either sees no hook or a
 * complete one. Plain accesses were a data race (ThreadSanitizer). */
typedef int (*sl_rt_netpoll_fn)(int);
typedef void (*sl_rt_netbreak_fn)(void);
#define SL_NETPOLL_HOOK() \
    ((sl_rt_netpoll_fn)__atomic_load_n(&sl_rt_netpoll_hook, __ATOMIC_ACQUIRE))
#define SL_NETBREAK_HOOK() \
    ((sl_rt_netbreak_fn)__atomic_load_n(&sl_rt_netpoll_break_hook, __ATOMIC_ACQUIRE))
#define SL_SET_NETPOLL_HOOKS(poll, brk) do { \
    __atomic_store_n(&sl_rt_netpoll_break_hook, (brk), __ATOMIC_RELEASE); \
    __atomic_store_n(&sl_rt_netpoll_hook, (poll), __ATOMIC_RELEASE); \
} while (0)
/* CLOCK_MONOTONIC ns when a worker last finished a poll of the reactor's
 * set (sl_net_worker_poll). Busy workers poll when it is SL_NETPOLL_BUSY_NS
 * old (sl_worker_run_loop), and the reactor thread stays out of epoll_wait
 * while it is fresh (sl_reactor_thread). */
static _Atomic long long sl_rt_netpoll_last_ns = 0;

/* Tier 10: a lexically-scoped chain of GC root lists, one per
 * currently in-flight call-site safepoint on this thread (the
 * same 'handle stack' shape OCaml's C FFI CAMLparam/CAMLlocal
 * uses). Walked by the collector (runtime_gc.c) via each
 * registered thread's own copy of this pointer. _Thread_local, so
 * every OS thread (main, the worker pool) gets its own independent,
 * correctly zero-initialized chain for free. */
/* SL_DEV_DECL_BEGIN */
typedef struct sl_safepoint {
    struct sl_safepoint *prev;
    void **roots;
    int nroots;
} sl_safepoint;


/* A cycle collector root buffer (sl_orc.c). Each task has its own, and so
 * does each thread for what it releases outside any task. A non-shared
 * object is only ever touched by the task that owns it, so only that task
 * may run trial deletion over it. The buffers were per thread once: a
 * task that moved left its roots behind, and the worker it left ran a
 * collection over them -- lowering counts in objects the task was still
 * using on another worker (ThreadSanitizer, httpc_reverse_proxy). */
typedef struct sl_orc_state {
    void **roots;
    size_t len;
    size_t cap;
    size_t threshold;
} sl_orc_state;
#define SL_ORC_STATE_DEFINED 1

/* What a panic drops on its way out of a frame (sl_uw_unwind). A slang
 * function that owns reference-counted locals keeps one sl_uw_frame on its
 * own C stack, linked from its task once it registers the first local;
 * each owned local takes a slot at a fixed index when it is declared, and
 * `n` is lowered as scopes end, before their locals are dropped. A slot
 * names the local's address and how to drop what it holds: an element kind
 * (SL_ELEM_RC, or an RC value's SL_ELEM_VAL + i, with its size), or one of
 * the two stack shapes below, whose local holds a pointer to a struct or
 * list on this frame. The frames live on the task's stack, so moving a
 * stack translates their links like any other word in it; the head is in
 * sl_task (uw_top). */
typedef struct sl_uw_slot {
    void *addr;
    int32_t kind;
    uint32_t size;
} sl_uw_slot;
typedef struct sl_uw_frame {
    struct sl_uw_frame *prev;
    sl_uw_slot *slots;
    int n;
    int on;
} sl_uw_frame;
#define SL_UW_STACK_STRUCT (-1) /* a gc struct or gc T box on this frame */
#define SL_UW_STACK_ARR    (-2) /* a list on this frame (sl_drop_arr) */
/* A function's pending defers: the slot's address is its defer state, whose
 * first word is the generated function running every defer still armed in
 * it (sl_dfr_<fn>, src/codegen/program.c). Run before the frame's locals
 * are dropped, since a deferred call may borrow them. */
#define SL_UW_DEFER        (-3)
/* -16 - i: drop function i of the program's table (sl_uw_register_drops):
 * an own box, an arena, a link, or a value struct holding one. Its slot's
 * address is NULL while the local is moved out. */
#define SL_UW_DROP_BASE    (-16)

/* Tier 11 first slice: the struct that will eventually be a real
 * scheduled task (src/codegen/runtime_sched.c has the rest of that
 * machinery -- context switch, growable stack, grow-and-relocate).
 * Defined here rather than there because sl_rt_safepoint_enter/exit
 * just below need sl_task's COMPLETE type at their own definition
 * site (they dereference ->safepoint_top), and runtime_sched.c is
 * emitted much later (after RUNTIME_GC and RUNTIME_CONTAINERS) --
 * a plain ordering requirement, not a change of ownership. For this
 * slice every OS thread (main, each spawned pthread) still gets
 * exactly one sl_task, created and torn down with the thread itself
 * (see sl_rt_register_thread, runtime_gc.c) -- no scheduler, no
 * second task, nothing behaviorally different from before. */
typedef struct sl_task {
    void *stack_base;   /* 16-byte-aligned usable base -- may NOT be
                           what malloc() actually returned; see
                           raw_base below */
    void *raw_base;     /* the mmap() base for the current stack --
                           sl_stack_unmap() THIS, never stack_base
                           directly. stack_base sits ONE GUARD PAGE
                           above it (sl_stack_map, runtime_sched.c), so
                           an overflow faults instead of silently
                           overwriting the next heap block. Historically
                           this was a malloc() return value, and the
                           16-byte alignment fudge mattered because
                           malloc isn't
                           on this machine's allocator, which is
                           exactly why freeing stack_base looked fine
                           in testing without actually being
                           correct) */
    size_t stack_size;
    void *rsp;
    struct sl_safepoint *safepoint_top;
    int grows_seen;
    struct sl_task *next;    /* primitive wait-list link, runtime_pool.c */
    struct sl_task *wq_prev; /* the reactor's waiter list is doubly linked
                                (runtime_net.c), so a ready task leaves it
                                in O(1); `next` is its forward link */
    int on_wq;               /* on a reactor waiter list now */
#ifdef SL_MEM_TRITIER
    sl_t2_arena t2_arena;    /* Tier 2 per-task bump-pointer arena */
#endif
    int wait_fd;             /* the (fd, direction) of its reactor wait, */
    int wait_rw;             /* so leaving by deadline frees its slot */
    int wait_closed;         /* its fd was closed while it waited */
    struct sl_task *runq_link; /* striped run-queue link -- never aliases
                                 next: a task is queued XOR parked. */
    void *entry_arg;
    unsigned char entry_arg_store[64];
    int entry_arg_owned;
    int is_main;             /* Tier 11 fourth slice: task-scoped (not
                                thread-scoped) replacement for the old
                                sl_rt_is_main_thread -- set once, only
                                for main()'s own top-level task. A
                                _Thread_local flag was safe only as
                                long as main's OS thread could never
                                run any task but its own; once it can
                                park (chan_send/recv) and its thread
                                joins the worker pool afterward, that
                                stopped being true -- sl_rt_error
                                below reads this per-TASK instead. */
    int parked;              /* set by sl_task_park (runtime_pool.c)
                                right before switching out; read and
                                cleared by sl_worker_after_switch
                                right after switching back in. */
    pthread_mutex_t *park_mu; /* the mutex sl_worker_after_switch must
                                unlock, once, immediately after the
                                switch is safely complete -- NULL if
                                not currently parked. */
    struct sl_task *parked_next; /* sl_parked linkage -- kept
                                separate from `next` above, since a
                                parked task is on BOTH a primitive-
                                specific wait list (via `next`, e.g.
                                a channel's own send/recv_waiters) AND
                                this global GC registry (via this
                                field) at the same time. */
    struct sl_task *parked_prev; /* the other half of parked_next, so a
                                resume unlinks in O(1): the walk it
                                replaced ran under sl_gc_mu, the lock
                                every park takes, once per resume over
                                every parked task -- at 512 connections
                                that walk halved point's throughput. */
    int on_parked;              /* on sl_parked now */
    long long sleep_deadline_ns; /* Tier 11 fifth slice: monotonic-ns
                                absolute wake time -- meaningful only
                                while this task is linked into
                                sl_time_sleepers (pkg_time/runtime.c)
                                via `next`, exactly like park_mu is
                                meaningful only while parked. */
    long long io_deadline_ns; /* absolute mono-ns; 0 means none.
                                meaningful while parked on the net
                                reactor wait list. */
    long long run_start_ns;  /* Tier 11 seventh slice (cooperative)
                                preemption): monotonic time this task's
                                CURRENT stint on an OS thread began --
                                set fresh by whoever switches INTO this
                                task (sl_worker_run_loop's normal
                                dispatch, and main's own one-off
                                switch-in, program.c), covering a fresh
                                submit, a resume-from-park, AND a
                                resume-from-preemption-yield uniformly. */
    unsigned long yield_check_counter; /* sampling counter for
                                sl_rt_maybe_yield -- see there. Per-task,
                                not per-thread, so it travels correctly
                                with a task that migrates OS threads. */
    int preempted;           /* set by sl_task_yield_now (runtime_pool.c)
                                right before switching out; read and
                                cleared by sl_worker_after_switch right
                                after switching back in -- same shape as
                                `parked` above, but mutually exclusive
                                with it: sl_task_park and
                                sl_task_yield_now are the only setters
                                of either flag, and neither can be
                                in flight while the other runs (both
                                only ever execute as the one currently-
                                running task's own code, on its own
                                OS thread, one at a time). */
    _Atomic int preempt_disable_depth; /* Tier 11 eighth slice (async
                                preemption): 0 = safe to async-preempt
                                this task right now. Incremented by
                                sl_preempt_handler as part of a
                                successful PC rewrite (before it
                                returns) and decremented by the
                                trampoline's own tail, as the LAST
                                register-safe instant before its final
                                jmp -- not any earlier, which the
                                standalone spike's own review found
                                still leaves a real, if narrow, re-
                                entrancy window (see the Tier 11 plan's
                                'Spike findings' section, Bug 1).
                                Bracketed by every existing runtime
                                function enumerated there (sl_alloc,
                                sl_task_park/resume/yield_now,
                                sl_task_stack_grow, sl_runq_push/
                                pop_blocking, chan/reactor/time's own
                                lock-held sections) so a task is never
                                async-preempted while holding one of
                                the runtime's own internal locks or
                                mid-transition. Primed to 1, not 0, by
                                sl_task_stack_init -- a task's virgin,
                                never-yet-dispatched first stint has a
                                real, empirically-reproduced vulnerable
                                window of its own (Bug 2), closed the
                                same way a resumed task's window
                                already is: held elevated until the
                                task's own first real instruction
                                releases it. */
    _Atomic int async_preempt_pending; /* ticker->handler de-dup --
                                set by the ticker right before
                                pthread_kill, cleared unconditionally
                                as the handler's first action so a
                                vetoed attempt doesn't permanently
                                starve this task of future ticks. */
    int async_preempted;      /* distinct from `preempted` above --
                                tells sl_gc_collect's run-queue walk
                                this task also needs the conservative
                                register+stack scan (a signal can land
                                anywhere, including inside an alloc-to-
                                store gap no safepoint bracket covers),
                                not just the precise safepoint-chain
                                walk a cooperative yield/park already
                                gets. */
    void *async_orig_pc;      /* stashed by sl_preempt_handler before
                                rewriting the interrupted PC; read back
                                by the trampoline on resume, via a
                                %rsp-relative effective address, never
                                through a register (see
                                runtime_sched.c). */
    void *async_resume_frame; /* arm64 only: the trampoline's register
                                save block, set just before it raises
                                SIGUSR2 to have the kernel restore every
                                register at once. arm64 has no way to
                                branch back without a free register --
                                see the aarch64 trampoline in
                                sl_sched.c. NULL except for that one
                                instant. */
    void *join;
    /* The innermost protected call this task is inside (sl_protect_run,
     * runtime_containers.c), or NULL: where a panic returns to instead of
     * ending the task. It points into this task's own stack, so
     * sl_task_grower_entry translates it with the safepoint chain. */
    struct sl_recover *recover;
    unsigned long long task_id; /* monotonic ID assigned in sl_task_stack_init */
    const char *spawn_at;       /* static literal "file.sl:line (fn)" or "main" */
    _Atomic(const char *) wait_reason; /* static literal wait reason while parked */
#ifdef SL_TSAN
    void *tsan_fiber;
    atomic_int tsan_switching;
#endif
#ifdef SL_ASAN
    void *asan_fake;              /* this task's fake stack, while switched out */
    void *asan_nat_fake;          /* the dispatching worker's, while t runs */
    const void *asan_nat_bottom;  /* that worker's native stack, as ASan */
    size_t asan_nat_size;         /* reported it when t was switched in */
#endif
    sl_orc_state orc;             /* this task's cycle roots (sl_orc.c) */
    sl_uw_frame *uw_top;          /* innermost frame a panic drops (sl_uw_unwind) */
} sl_task;

/* A protected call's way back (sl_protect_run). `regs` is what
 * sl_recover_save stores: the callee-saved registers, the stack pointer
 * and the return address, unmangled. It lives in sl_protect_run's own
 * frame, so when a stack grows, the relocation's scan of every live
 * stack word translates the saved stack and frame pointers like any
 * other. */
typedef struct sl_recover {
    void *regs[24];
    struct sl_recover *prev;
    struct sl_safepoint *safepoint_top;
    void *join;
    int preempt_depth;
    sl_uw_frame *uw_top; /* where a panic's unwinding stops */
} sl_recover;

/* runtime_sched.c's asm: save returns 0, and returns 1 a second time
 * when sl_recover_jump(regs) is called. */
__attribute__((returns_twice)) int sl_recover_save(void **regs);
__attribute__((noreturn)) void sl_recover_jump(void **regs);
/* SL_DEV_DECL_END */


static void sl_join_fail(void *j, const char *msg);
static void sl_join_task_done(void *j);
static void sl_uw_unwind(sl_task *t, sl_uw_frame *stop, int run_defers); /* sl_containers.c */

/* Tier 11 second slice: the scheduler's own run queue. Defined here,
 * not in runtime_pool.c where the rest of the pool machinery lives,
 * for the same ordering reason as sl_task itself above --
 * sl_gc_collect's own run-queue walk (runtime_gc.c, rooting every
 * queued task's entry_arg) needs the complete type and the
 * sl_global_runq variable both visible at its own definition site,
 * well before RUNTIME_POOL is emitted. runtime_pool.c's own content
 * just uses these, it doesn't redefine them. */
typedef struct sl_runq {
    sl_task *head, *tail;
    pthread_mutex_t mu;
    pthread_cond_t not_empty;
    _Atomic int shutdown;
} sl_runq;
static sl_runq sl_global_runq = {
    .mu = PTHREAD_MUTEX_INITIALIZER,
    .not_empty = PTHREAD_COND_INITIALIZER,
};

/* Wake-up redesign: per-worker sleep stripes + hashed run queues. A
    queued task lives on exactly one stripe via runq_link. A parked
    task lives on exactly one primitive wait list via next. The two
    linkages never alias, so queue surgery cannot corrupt a park list
    and vice versa. Workers pop their own stripe lock-free-ish first,
    steal siblings next, and sleep on the global doorbell only when
    every stripe is empty. Every push broadcasts the doorbell, so no
    sleeper misses a task parked on a foreign stripe. */
#define SL_RUNQ_STRIPES 16
typedef struct sl_runq_stripe {
    sl_task *head, *tail;
    pthread_mutex_t mu;
    _Atomic int count;
} sl_runq_stripe;
static sl_runq_stripe sl_runq_stripes[SL_RUNQ_STRIPES] = {
    [0 ... SL_RUNQ_STRIPES - 1] = {
        .mu = PTHREAD_MUTEX_INITIALIZER,
    },
};

static inline unsigned sl_runq_stripe_for(const sl_task *t) {
    uintptr_t h = (uintptr_t)t;
    h ^= h >> 16;
    h *= (uintptr_t)0x9e3779b1u;
    h ^= h >> 13;
    return (unsigned)(h % (uintptr_t)SL_RUNQ_STRIPES);
}

/* runnext: one slot per worker holding the task the task running there
    just made runnable (woke or spawned). The worker runs it next, while
    its caches still hold what the two share -- a request handed to a
    child and back, a channel's sender and receiver -- instead of it
    queueing fairly behind every other runnable task and landing on
    whichever worker comes by. Go's scheduler does the same.

    Fairness is kept three ways (see sl_pool.c): a runnext task inherits
    the time slice of the chain it continues, so a pair waking each other
    cannot hold a worker past one quantum; a task already in a slot is
    displaced onto the fair stripes when another takes its place; and an
    idle worker steals slots, so a task never waits on a busy worker while
    another sits idle. A slot's task counts in sl_global_runq_count, so
    cooperative yield and async preemption still see it waiting.

    Index = the worker's pool slot; the last entry is main's own OS
    thread, which runs tasks too. A slot is one of the collector's root
    sources, walked wherever the stripes are (sl_gc.c). Written only by
    running workers (a task waking or spawning, a worker taking its own)
    and by idle workers stealing before they sleep -- none of which can
    overlap a collection's mark, which waits for every worker to ack or
    block. */
#define SL_RUNNEXT_SLOTS (256 + 1)
static _Atomic(sl_task *) sl_runnext[SL_RUNNEXT_SLOTS];
/* How many pool workers exist (set once by sl_pool_start); slots past it
    are unused except main's, the last. */
static long sl_pool_nworkers = 0;
/* This thread's runnext slot, or -1 on a thread that runs no tasks (the
    reactor, timer, signal and DNS threads -- their wakeups go to the
    stripes). Read from task context only inside a preempt bracket (see
    sl_rt_cur's comment on thread-locals under async preemption). */
static _Thread_local int sl_rt_runnext_idx = -1;

static _Atomic unsigned long long sl_sched_stat_submit = 0;
/* Sleeping workers woken because a task went into a runnext slot
 * (sl_runq_ready_to): a joined spawn or a join's completion should cause
 * none, since its own worker runs the task next. */
static _Atomic unsigned long long sl_sched_stat_runnext_wakes = 0;
/* Times a worker asleep on the run queue's doorbell woke up
 * (sl_runq_pop_blocking). One task queued should wake at most one. */
static _Atomic unsigned long long sl_sched_stat_idle_wakes = 0;
/* Parks and resumes that found the parked registry's lock held and had
 * to wait for it (sl_parked_shard_lock). */
static _Atomic unsigned long long sl_sched_stat_park_lock_waits = 0;
/* Reactor waits that carried a deadline, and those that had to nudge the
 * reactor to recompute its sleep (sl_net.c, sl_reactor_wake_at). */
static _Atomic unsigned long long sl_sched_stat_deadline_waits = 0;
static _Atomic unsigned long long sl_sched_stat_reactor_nudges = 0;
static _Atomic unsigned long long sl_sched_stat_resume = 0;
static _Atomic unsigned long long sl_sched_stat_dispatch = 0;
static _Atomic unsigned long long sl_sched_stat_preempt_yield = 0;
static _Atomic unsigned long long sl_sched_stat_preempt_async = 0;
/* Async preemptions whose trampoline called into C with a stack off the
   ABI's 16-byte alignment (sl_preempt_yield's probe). Must stay 0. */
static _Atomic unsigned long long sl_sched_stat_preempt_misaligned = 0;

static inline int sl_rt_env_flag(_Atomic int *slot, const char *name) {
    int v = atomic_load_explicit(slot, memory_order_relaxed);
    if (v < 0) {
        v = getenv(name) ? 1 : 0;
        atomic_store_explicit(slot, v, memory_order_relaxed);
    }
    return v;
}

static int sl_sched_stat_enabled(void) {
    static _Atomic int cached = -1;
    return sl_rt_env_flag(&cached, "SLANG_SCHED_STAT");
}

static void sl_sched_stat_dump(void) {
    if (!sl_sched_stat_enabled())
        return;
    unsigned long long submit = atomic_load_explicit(&sl_sched_stat_submit,
                                                     memory_order_relaxed);
    unsigned long long resume = atomic_load_explicit(&sl_sched_stat_resume,
                                                     memory_order_relaxed);
    unsigned long long dispatch = atomic_load_explicit(
        &sl_sched_stat_dispatch, memory_order_relaxed);
    unsigned long long pyield = atomic_load_explicit(
        &sl_sched_stat_preempt_yield, memory_order_relaxed);
    unsigned long long async = atomic_load_explicit(
        &sl_sched_stat_preempt_async, memory_order_relaxed);
    unsigned long long misaligned = atomic_load_explicit(
        &sl_sched_stat_preempt_misaligned, memory_order_relaxed);
    unsigned long long dwaits = atomic_load_explicit(
        &sl_sched_stat_deadline_waits, memory_order_relaxed);
    unsigned long long nudges = atomic_load_explicit(
        &sl_sched_stat_reactor_nudges, memory_order_relaxed);
    unsigned long long rn_wakes = atomic_load_explicit(
        &sl_sched_stat_runnext_wakes, memory_order_relaxed);
    unsigned long long idle_wakes = atomic_load_explicit(
        &sl_sched_stat_idle_wakes, memory_order_relaxed);
    unsigned long long park_waits = atomic_load_explicit(
        &sl_sched_stat_park_lock_waits, memory_order_relaxed);
    fprintf(stderr, "slang-sched-stat workers=%ld submits=%llu resumes=%llu dispatches=%llu preempt_yields=%llu async_preempts=%llu misaligned_preempts=%llu deadline_waits=%llu reactor_nudges=%llu runnext_wakes=%llu idle_wakes=%llu park_lock_waits=%llu\n",
            sl_pool_nworkers, submit, resume, dispatch, pyield, async,
            misaligned, dwaits, nudges, rn_wakes, idle_wakes, park_waits);
}

__attribute__((destructor))
static void sl_sched_stat_atexit(void) { sl_sched_stat_dump(); }

/* Tier 11 seventh slice: a relaxed, heuristic-only count of tasks
 * currently sitting on sl_global_runq -- NOT used for any correctness
 * decision, only to answer 'is anyone else waiting for a worker right
 * now' from sl_rt_maybe_yield without taking q->mu on every checkpoint.
 * An unsynchronized peek at q->head itself would be a real, TSan-
 * flagged data race (concurrent unlocked read vs. locked writes); this
 * sidesteps that with a properly-synchronized atomic instead. Updated,
 * under q->mu (already held at both call sites), by sl_runq_push/
 * sl_runq_pop_blocking (runtime_pool.c) -- exhaustive: those two
 * functions are the only places a task ever enters or leaves this
 * queue (sl_runq_shutdown does not drain it). A stale read here is
 * harmless either way -- worst case, a spurious skipped or attempted
 * yield, never a correctness issue -- so relaxed ordering is
 * appropriate; nothing else is synchronized through this variable. */
static _Atomic int sl_global_runq_count = 0;

/* Tier 11 fourth slice: the parked-task GC registry. A parked
 * task (chan_send/recv, this slice; net/time, later) is reachable
 * from neither a registered thread's task_slot (the worker that
 * parked it reassigns that back to its own idle sentinel) nor the
 * run queue (it's on some primitive's own wait list instead, e.g. a
 * channel's send/recv_waiters) -- without this, its roots are simply
 * never marked. Declared here, not in runtime_pool.c where the rest
 * of the park/resume machinery lives, for the same ordering reason
 * as sl_global_runq itself just above: sl_gc_collect needs the
 * complete picture at its own definition site, well before
 * RUNTIME_POOL is emitted.
 *
 * Sharded by task address, each shard guarded by its own mutex. It was
 * one list guarded by sl_gc_mu, which every park and every resume took:
 * under request/response load that is two acquisitions of one global
 * lock per request, from every worker and the network poller, and they
 * were ~13% of a 4-worker server's futex calls. A park or a resume needs
 * exclusion only from the collector, never from another park or resume,
 * so each takes its task's shard alone, and a collection takes every
 * shard (sl_parked_lock_all) for as long as it holds sl_gc_mu. Lock
 * order: sl_gc_mu, then shards in index order, then the run queues. */
#define SL_PARKED_SHARDS 64
typedef struct sl_parked_shard {
    pthread_mutex_t mu;
    sl_task *head;
} __attribute__((aligned(64))) sl_parked_shard;
static sl_parked_shard sl_parked[SL_PARKED_SHARDS] = {
    [0 ... SL_PARKED_SHARDS - 1] = { .mu = PTHREAD_MUTEX_INITIALIZER },
};

static inline sl_parked_shard *sl_parked_for(const sl_task *t) {
    uintptr_t h = (uintptr_t)t;
    h ^= h >> 16;
    h *= (uintptr_t)0x9e3779b1u;
    h ^= h >> 13;
    return &sl_parked[h % (uintptr_t)SL_PARKED_SHARDS];
}

/* The collector's side: after sl_gc_mu, before the root walks, held
 * until the collection releases the world. */
static void sl_parked_lock_all(void) {
    for (int i = 0; i < SL_PARKED_SHARDS; i++)
        pthread_mutex_lock(&sl_parked[i].mu);
}

static void sl_parked_unlock_all(void) {
    for (int i = SL_PARKED_SHARDS - 1; i >= 0; i--)
        pthread_mutex_unlock(&sl_parked[i].mu);
}

/* sl_rt_current_task->safepoint_top is now the one live chain (it
 * replaces what used to be a bare _Thread_local sl_safepoint*
 * variable) -- sl_rt_task_storage is that thread's own sl_task,
 * zeroed and pointed to by sl_rt_current_task inside
 * sl_rt_register_thread() before any safepoint bracket can run.
 * Both are _Thread_local for exactly the reason the old variable
 * was: every OS thread (main, the worker pool, any spawn
 * trampoline) gets its own independent, correctly zero-initialized
 * copy for free. */
static _Thread_local _Alignas(16) sl_task sl_rt_task_storage;
SL_API _Thread_local sl_task *sl_rt_current_task = NULL;

/* Tier 11 eighth slice: the async-preemption generation counter, and
 * the reason sl_rt_cur() below exists at all rather than every caller
 * just reading sl_rt_current_task directly the way they all used to.
 *
 * Reading a _Thread_local is NOT a single instruction on Darwin. It is
 * a CALL through the variable's TLV descriptor into dyld's own
 * _tlv_get_addr, which returns THE CALLING THREAD'S address for that
 * variable; the caller then dereferences it. Disassembled, every
 * `sl_rt_current_task` read in this file compiles to exactly:
 *
 *     leaq  sl_rt_current_task(%rip), %rdi
 *     callq *(%rdi)            # _tlv_get_addr -> %rax = THIS thread's slot
 *     movq  (%rax), %rax       # %rax = the task
 *
 * and between those last two instructions %rax holds a THREAD-AFFINE
 * ADDRESS. A green thread that is async-preempted anywhere in that
 * window -- inside _tlv_get_addr's own body, or on the single
 * instruction after it returns -- resumes on a DIFFERENT OS thread
 * with that stale address still in %rax, and then loads the ORIGINAL
 * worker's sl_rt_current_task, which by then names whatever task that
 * worker picked up next (or its idle sentinel). Every caller then
 * operates on the WRONG TASK. Concretely, and both reproduced:
 *   - sl_rt_preempt_disable's increment lands on some other task while
 *     the matching sl_rt_preempt_enable (a fresh, correct read on the
 *     new thread) decrements this one -- so this task's own
 *     preempt_disable_depth drifts NEGATIVE, its next legitimate
 *     bracket reads 0 instead of 1, and sl_preempt_handler (whose
 *     entire veto is 'depth != 0') async-preempts it in the middle of
 *     a critical section. Caught red-handed: a task suspended inside
 *     sl_gc_collect's own sweep, mid-free(), taking the whole process
 *     down with it (every worker spinning in sl_gc_ack_and_wait for a
 *     collection whose collector was sitting on the run queue).
 *   - sl_rt_safepoint_exit, which reads the TLS variable TWICE (once
 *     to load ->safepoint_top->prev, once to store it back), writes
 *     this task's ->prev into a DIFFERENT task's safepoint_top --
 *     silently over-popping a chain that belongs to someone else.
 *     That is the sl_rt_safepoint_exit-with-safepoint_top==NULL crash,
 *     and equally the collector walking a queued task's chain through
 *     a dangling sl_safepoint*.
 *
 * Forcing a single-instruction TLS model would fix it at the root, but
 * does not work here: clang on Darwin accepts
 * __attribute__((tls_model("local-exec"))) / ("initial-exec") and
 * then emits the identical _tlv_get_addr call anyway (verified by
 * disassembling all three models). A PC-range veto in the handler
 * cannot close it either -- the vulnerable window straddles dyld's
 * text and the caller's, and its tail is a single instruction in
 * arbitrary caller code.
 *
 * So instead of preventing the migration, sl_rt_cur() DETECTS it and
 * redoes the read. This counter is bumped by sl_preempt_yield
 * (runtime_sched.c) on the far side of every async suspension, i.e.
 * after the task has been resumed and before it returns to the
 * instruction it was interrupted at. A read that observes the same
 * value before and after therefore provably did not straddle an async
 * suspension of ITS OWN task, and its result is trustworthy. A bump by
 * some OTHER task in the window is a false positive that costs one
 * harmless retry. Global rather than per-task on purpose: finding the
 * per-task counter would itself require the read we are trying to
 * validate. Plain global, so reading it is a RIP-relative load with no
 * thread-affine address anywhere in it. */
static _Atomic unsigned long sl_rt_async_epoch = 0;

/* The one safe way to ask 'which task am I' from code that can be
 * async-preempted (i.e. anywhere preempt_disable_depth may be 0).
 * Returns NULL on threads that never registered a task (the timer,
 * reactor, ticker and signal threads), exactly like a bare read did.
 *
 * seq_cst on both loads is load-bearing and not superstition: the
 * point is to pin the plain TLS read BETWEEN them, so neither the
 * compiler nor the CPU may hoist it above the first load or sink it
 * below the second. On x86_64 a seq_cst load is still a plain mov, so
 * the steady-state cost is two extra loads and a compare.
 *
 * The loop is not a spin in any meaningful sense: the window it
 * re-runs is a handful of instructions, and async suspensions arrive
 * on the order of hundreds per second per worker, so a retry is
 * already rare and a second consecutive one is vanishingly so.
 *
 * The rule this establishes, for anyone adding runtime code later:
 * ANY read of sl_rt_current_task (or of any other _Thread_local in
 * this runtime) that can execute with preempt_disable_depth == 0 must
 * go through sl_rt_cur(). Inside a preempt bracket no migration can
 * occur mid-read, but that alone does NOT make a bare read safe from
 * code that runs on a task stack: the bracket stops the task moving,
 * not the compiler reusing a thread pointer it loaded before the
 * bracket began -- see SL_RT_TLS_ADDR_FN below. So task-stack code
 * reads sl_rt_current_task through SL_RT_TLS_CUR() (inside a bracket)
 * or sl_rt_cur() (outside one), and every other thread-local through
 * its SL_RT_TLS_ADDR_FN accessor, inside a bracket. Bare reads are for
 * code that only ever runs on a thread's own native stack: the worker
 * loop, sl_worker_after_switch, thread registration.
 * sl_preempt_handler itself is a deliberate exception in the other
 * direction: it runs synchronously on the interrupted thread with the
 * interrupted code stopped, so no migration can occur underneath it
 * and a direct read there is not merely safe but the only meaningful
 * one. */
/* The actual thread-local read, deliberately opaque to the
 * optimizer. This exists because sl_rt_cur's retry loop is useless
 * without it -- a fact established by disassembly, not by argument.
 *
 * At -O0 the loop works. At -O2, clang hoisted BOTH the
 * _tlv_get_addr call and the load out of the loop, leaving:
 *
 *     movq  sl_rt_async_epoch(%rip), %rcx
 *     movq  sl_rt_async_epoch(%rip), %rdx
 *     cmpq  %rdx, %rcx
 *     jne   .retry
 *     movq  0x20(%rax), %rcx      # %rax cached from far earlier
 *
 * i.e. it re-read the GUARD on every iteration and never re-read the
 * thing being guarded, so it could not detect anything. The result
 * was a hard SIGSEGV in ~35% of runs of tests/spawn at -O2, faulting
 * on t->safepoint_top->prev with safepoint_top NULL -- precisely the
 * symptom sl_rt_safepoint_exit's own comment predicts.
 *
 * The hoist is entirely legal, and the reason is worth stating
 * plainly because it invalidates the obvious fix: sl_rt_current_task
 * is _Thread_local, so the compiler knows NO OTHER THREAD CAN WRITE
 * IT and is free to treat the read as loop-invariant. That also
 * makes seq_cst atomics powerless here -- they order this thread's
 * accesses as observed by others; they do not compel a re-read of a
 * variable the compiler has already proved stable. (An earlier
 * version of sl_rt_cur's comment claimed the two seq_cst loads
 * 'pin the plain TLS read between them'. They do not, and the
 * disassembly above is what settles it.) volatile alone is no fix
 * either: it would force the LOAD to repeat while still letting the
 * thread-affine ADDRESS be hoisted, which is the half that actually
 * matters -- a repeated load from the wrong thread's slot is still
 * wrong.
 *
 * So the barrier has to defeat the compiler's stability assumption
 * outright. noinline stops the body being merged into a caller where
 * it could be hoisted; the empty asm volatile with a memory clobber
 * makes the call itself unmovable and un-CSE-able, so each call in
 * sl_rt_cur's loop genuinely re-resolves the thread-local on
 * whatever OS thread is running at that moment. */
/* Gated on __OPTIMIZE__, and that gate is a correctness statement
 * rather than a micro-optimization. The hazard IS the optimizer: at
 * -O0 the compiler emits the _tlv_get_addr call and the load afresh
 * on every iteration already, so the plain read is correct there and
 * the barrier would buy nothing. It is not free, either -- sl_rt_cur
 * runs at every safepoint enter and exit, and forcing an
 * un-inlinable call there measured 10-15% slower on
 * stress_test/programs/worker_fanout at -O0, which is the
 * configuration slangc actually ships today (src/main.c passes no -O
 * flag). Paying that at -O0 to fix a bug that cannot occur at -O0
 * would be a straight loss, so the plain read stays there and the
 * barrier appears only where the hoist it defeats is possible. */
/* SL_DEV_DECL_BEGIN */
#if defined(__OPTIMIZE__) || defined(SL_TSAN)
SL_NO_TSAN __attribute__((noinline))
static sl_task *sl_rt_tls_read_current_task(void) {
    __asm__ __volatile__("" ::: "memory");
    sl_task *t = sl_rt_current_task;
    __asm__ __volatile__("" : "+r"(t) :: "memory");
    return t;
}
SL_NO_TSAN __attribute__((noinline))
static void sl_rt_tls_set_current_task(sl_task *t) {
    __asm__ __volatile__("" ::: "memory");
    sl_rt_current_task = t;
    __asm__ __volatile__("" ::: "memory");
}
#define SL_RT_TLS_CUR() sl_rt_tls_read_current_task()
#define SL_RT_TLS_SET_CUR(t) sl_rt_tls_set_current_task((t))
#else
/* A macro, not a static inline wrapper: at -O0 clang does not inline
 * anything, so a wrapper function would still cost a real call per
 * safepoint enter and exit -- the very overhead this gate exists to
 * avoid. Expanding to the bare read makes the -O0 path byte-for-byte
 * what it was before this accessor existed. */
#define SL_RT_TLS_CUR() (sl_rt_current_task)
#define SL_RT_TLS_SET_CUR(t) (sl_rt_current_task = (t))
#endif
/* SL_DEV_DECL_END */

/* Defines fn() returning the calling OS thread's address of the
 * thread-local var, for task-stack code, which calls it inside a
 * preempt bracket and uses the result before the bracket ends.
 *
 * On aarch64 a thread-local's address is the thread pointer (read from
 * tpidr_el0 into an ordinary register) plus an offset, and GCC treats
 * the thread pointer as constant for the whole function: at -O3 it
 * reads it once and keeps it in a callee-saved register across every
 * call, including the calls that switch the task to another worker.
 * An inlined spawn entry read it on the first worker, before the loop
 * that parks, and used it at the final switch-out after the task had
 * moved: the task saved its finished context into the first worker's
 * current task, which later resumed into it ("spawn task entry resumed
 * after switching back", tests/sched_runnext on linux-arm64 CI). Clang
 * on Darwin does the same with a thread-local's TLV address: a spawn
 * loop resolved the task cache's address once, above the loop, and
 * popped the first worker's cache after moving (tests/spawn_churn).
 * Only Linux x86_64 is immune, addressing thread-locals through %fs on
 * each access. A preempt bracket does not help, since the address was
 * computed before the bracket. A noinline call reads it afresh on
 * whichever thread makes the call, and the asm keeps the call from
 * being treated as pure and merged with an earlier one. At -O0 every
 * access re-reads it anyway, so the plain address is enough there. */
#ifdef __OPTIMIZE__
#define SL_RT_TLS_ADDR_FN(fn, type, var)                     \
    __attribute__((noinline)) static type *fn(void) {        \
        __asm__ __volatile__("" ::: "memory");               \
        type *p = &(var);                                    \
        __asm__ __volatile__("" : "+r"(p) :: "memory");      \
        return p;                                            \
    }
#else
#define SL_RT_TLS_ADDR_FN(fn, type, var) \
    static inline type *fn(void) { return &(var); }
#endif

SL_RT_TLS_ADDR_FN(sl_rt_tls_runnext_idx, int, sl_rt_runnext_idx)

SL_API_INLINE sl_task *sl_rt_cur(void) {
    for (;;) {
        unsigned long e1 = atomic_load_explicit(&sl_rt_async_epoch,
                                                 memory_order_seq_cst);
        sl_task *t = SL_RT_TLS_CUR();
        unsigned long e2 = atomic_load_explicit(&sl_rt_async_epoch,
                                                 memory_order_seq_cst);
        if (e1 == e2) return t;
    }
}

/* Tier 11 eighth slice (async preemption): the enumerable-function-
 * list guard from the plan's own §6 -- every existing runtime
 * function that holds one of the runtime's own internal locks or is
 * mid-transition brackets itself with these, so sl_preempt_handler
 * (not yet landed -- these calls are no-ops in every sense until it
 * exists, since nothing reads preempt_disable_depth yet) can never
 * decide to async-preempt a task while it holds sl_gc_mu, a channel's
 * own lock, the reactor's, the timer's, or is mid-sl_ctx_switch-
 * adjacent bookkeeping -- exactly the hazard finding 2/6 of the
 * design review names (freezing a held lock while queued deadlocks a
 * later, unrelated collection attempt on a different thread, not
 * just corrupts state). A plain nesting counter, not a boolean --
 * these compose correctly when one guarded function calls another
 * (e.g. sl_task_resume calling sl_runq_push while already inside its
 * own bracket). acq_rel on both operations: the corresponding
 * decrement must never be reordered ahead of whatever the bracketed
 * section actually did. */
SL_API_INLINE void sl_rt_preempt_disable(void) {
    /* NULL-guarded, not just defensively: sl_task_resume (one of the
     * guarded functions below) is also called from the timer and
     * reactor threads waking a sleeping/net-parked task -- neither
     * calls sl_rt_register_thread (their own design comments already
     * establish they never drive a task and are proven safe from an
     * unregistered caller), so sl_rt_current_task is genuinely NULL
     * on those threads, not just theoretically. This bracket only
     * means anything for a POOL WORKER thread anyway -- the ticker
     * (runtime_pool.c) only ever targets sl_pool_workers[], so a
     * thread with no current task is never an async-preemption
     * target and this is correctly a no-op for it, not a crash.
     *
     * Via sl_rt_cur(), and via a SINGLE call to it rather than the two
     * bare reads (one for the NULL test, one for the increment) this
     * used to make: this is the bootstrap edge of the whole preemption-
     * disable mechanism -- by construction it runs with depth 0, so it
     * is the one bracket that cannot protect its own acquisition, and a
     * stale thread-affine TLS address here sends the increment to some
     * other task entirely. See sl_rt_async_epoch's own comment above
     * for the full mechanism and the two crashes it produced. */
    sl_task *t = sl_rt_cur();
    if (t)
        atomic_fetch_add_explicit(&t->preempt_disable_depth,
                                   1, memory_order_acq_rel);
}
SL_API_INLINE void sl_rt_preempt_enable(void) {
    sl_task *t = sl_rt_cur();
    if (t)
        atomic_fetch_sub_explicit(&t->preempt_disable_depth,
                                   1, memory_order_acq_rel);
}

/* Where main()/each worker (runtime_pool.c) saves its own
 * OS-provided-stack context before switching onto a task's buffer --
 * one shared slot per OS thread, since only ever one such switch-in
 * is in flight per thread at a time. Defined here (moved up from
 * runtime_sched.c, Tier 11 third slice) because sl_rt_error below
 * needs it at its own definition site, well before RUNTIME_SCHED is
 * emitted -- same ordering reason as sl_task itself above. */
SL_API _Thread_local void *sl_rt_native_rsp;

/* SL_DEV_DECL_BEGIN */
#if defined(__OPTIMIZE__) || defined(SL_TSAN)
SL_NO_TSAN __attribute__((noinline))
static void *sl_rt_tls_read_native_rsp(void) {
    __asm__ __volatile__("" ::: "memory");
    void *p = sl_rt_native_rsp;
    __asm__ __volatile__("" : "+r"(p) :: "memory");
    return p;
}
#define SL_RT_TLS_NATIVE_RSP() sl_rt_tls_read_native_rsp()
#else
#define SL_RT_TLS_NATIVE_RSP() (sl_rt_native_rsp)
#endif
/* SL_DEV_DECL_END */

#ifdef SL_TSAN
static _Thread_local void *sl_rt_native_fiber;
SL_NO_TSAN __attribute__((noinline))
static void *sl_rt_tls_read_native_fiber(void) {
    __asm__ __volatile__("" ::: "memory");
    void *p = sl_rt_native_fiber;
    __asm__ __volatile__("" : "+r"(p) :: "memory");
    return p;
}
SL_NO_TSAN __attribute__((noinline))
static void sl_rt_tls_set_native_fiber(void *p) {
    __asm__ __volatile__("" ::: "memory");
    sl_rt_native_fiber = p;
    __asm__ __volatile__("" ::: "memory");
}
#define SL_RT_TLS_NATIVE_FIBER() sl_rt_tls_read_native_fiber()
#define SL_TSAN_ACQUIRE(t) __tsan_acquire((t))
#define SL_TSAN_RELEASE(t) __tsan_release((t))
/* Into a task with sync, out of it without. TSan reports each fiber as a
 * thread of its own, so with no_sync both ways the worker's own writes --
 * its thread-locals' initialisation, its slot index -- looked unordered
 * with the task that reads them on the same OS thread (the runnext read
 * in sl_runq_ready_to, tests/mutex under SLANG_RACE=1 on CI). A sync
 * switch orders what the worker did before the switch ahead of the task,
 * which it is. Nothing flows back out of a task into its worker, so two
 * tasks that happen to run in turn on one worker still get no ordering
 * between them from the switch and their races are still seen. */
#define SL_TSAN_SWITCH_TO_TASK(t) do { \
    sl_rt_tls_set_native_fiber(__tsan_get_current_fiber()); \
    __tsan_switch_to_fiber((t)->tsan_fiber, 0); \
    __tsan_acquire((t)); \
} while (0)
#define SL_TSAN_SWITCH_TO_NATIVE(t) do { \
    __tsan_release((t)); \
    __tsan_switch_to_fiber(SL_RT_TLS_NATIVE_FIBER(), __tsan_switch_to_fiber_no_sync); \
} while (0)
#else
/* SL_DEV_DECL_BEGIN */
#define SL_TSAN_ACQUIRE(t) ((void)(t))
#define SL_TSAN_RELEASE(t) ((void)(t))
#define SL_TSAN_SWITCH_TO_TASK(t) ((void)(t))
#define SL_TSAN_SWITCH_TO_NATIVE(t) ((void)(t))
/* SL_DEV_DECL_END */
#endif

/* AddressSanitizer's fiber protocol: __sanitizer_start_switch_fiber names
 * the stack about to be entered, __sanitizer_finish_switch_fiber runs first
 * thing on it. A task records the native stack it came from each time it is
 * switched in (t is reached through the task, not thread-local storage, so a
 * task resumed on another worker records that worker's). */
/* SL_DEV_DECL_BEGIN */
#ifdef SL_ASAN
#define SL_ASAN_TO_TASK(t) \
    __sanitizer_start_switch_fiber(&(t)->asan_nat_fake, (t)->stack_base, \
                                   (t)->stack_size)
#define SL_ASAN_NATIVE_RESUMED(t) \
    __sanitizer_finish_switch_fiber((t)->asan_nat_fake, NULL, NULL)
#define SL_ASAN_TO_NATIVE(t) \
    __sanitizer_start_switch_fiber(&(t)->asan_fake, (t)->asan_nat_bottom, \
                                   (t)->asan_nat_size)
#define SL_ASAN_TASK_RESUMED(t) \
    __sanitizer_finish_switch_fiber((t)->asan_fake, &(t)->asan_nat_bottom, \
                                    &(t)->asan_nat_size)
#else
#define SL_ASAN_TO_TASK(t) ((void)(t))
#define SL_ASAN_NATIVE_RESUMED(t) ((void)(t))
#define SL_ASAN_TO_NATIVE(t) ((void)(t))
#define SL_ASAN_TASK_RESUMED(t) ((void)(t))
#endif
/* SL_DEV_DECL_END */
/* SL_DEV_DECL_BEGIN */
/* Every switch between a task and a worker's native stack, for both
 * sanitizers. */
#define SL_SWITCH_TO_TASK(t) do { SL_TSAN_SWITCH_TO_TASK(t); \
                                  SL_ASAN_TO_TASK(t); } while (0)
#define SL_SWITCH_TO_NATIVE(t) do { SL_TSAN_SWITCH_TO_NATIVE(t); \
                                    SL_ASAN_TO_NATIVE(t); } while (0)
/* SL_DEV_DECL_END */

static void sl_task_stack_grow(sl_task *t); /* runtime_sched.c, forward here */
/* SL_DEV_DECL_BEGIN */
void sl_ctx_switch(void **old_rsp_slot, void *new_rsp);
/* SL_DEV_DECL_END */ /* runtime_sched.c,
    forward here for the same reason -- sl_rt_error below needs it at
    its own definition site; defined for real, in assembly, still in
    RUNTIME_SCHED. */
void sl_rt_call_on_stack(void (*fn)(void *), void *arg, void *top); /* runtime_sched.c,
    assembly; see sl_rt_native_stack_top for the one stack it is used
    with. */
static void sl_task_park(pthread_mutex_t *held_mu); /* runtime_pool.c,
    forward here -- sl_chan_send/recv (RUNTIME_CONTAINERS, emitted
    right after this file) call it directly, but it's defined for
    real in RUNTIME_POOL, emitted last. */
static void sl_task_resume(sl_task *t); /* runtime_pool.c, forward here,
    same reason. */
static inline void sl_task_set_wait(sl_task *t, const char *reason) {
    if (t)
        atomic_store_explicit(&t->wait_reason, reason, memory_order_relaxed);
}

static inline const char *sl_task_get_wait(sl_task *t) {
    return t ? atomic_load_explicit(&t->wait_reason, memory_order_relaxed)
             : NULL;
}

static void sl_task_resume_local(sl_task *t); /* runtime_pool.c, the same */

/* Profiling symbol table populated once by main() in generated C. Uses a
 * generic function pointer type in the static table so PIC/PIE relocations
 * compile cleanly under C11 -Wall -Wextra without object-cast warnings. */
/* SL_DEV_DECL_BEGIN */
typedef void (*sl_fn_ptr)(void);
typedef struct sl_fn_sym {
    sl_fn_ptr addr;
    const char *name;
    const char *loc;
} sl_fn_sym;
/* SL_DEV_DECL_END */
SL_API const sl_fn_sym *sl_prof_syms = NULL;
SL_API size_t sl_prof_nsyms = 0;
static uintptr_t sl_preempt_text_lo = 0;
static uintptr_t sl_preempt_text_hi = 0;

typedef struct sl_prof_sym_entry {
    uintptr_t addr;
    const char *name;
    const char *loc;
} sl_prof_sym_entry;
static sl_prof_sym_entry *sl_prof_sorted = NULL;
static size_t sl_prof_sorted_n = 0;
static pthread_once_t sl_prof_sort_once = PTHREAD_ONCE_INIT;

static int sl_prof_sym_cmp(const void *a, const void *b) {
    uintptr_t x = ((const sl_prof_sym_entry *)a)->addr;
    uintptr_t y = ((const sl_prof_sym_entry *)b)->addr;
    return (x > y) - (x < y);
}

static void sl_prof_sort_init(void) {
    if (!sl_prof_syms || sl_prof_nsyms == 0)
        return;
    sl_prof_sym_entry *arr = (sl_prof_sym_entry *)malloc(
        sl_prof_nsyms * sizeof(*arr));
    if (!arr)
        return;
    for (size_t i = 0; i < sl_prof_nsyms; i++) {
        arr[i].addr = (uintptr_t)sl_prof_syms[i].addr;
        arr[i].name = sl_prof_syms[i].name;
        arr[i].loc = sl_prof_syms[i].loc;
    }
    qsort(arr, sl_prof_nsyms, sizeof(*arr), sl_prof_sym_cmp);
    sl_prof_sorted = arr;
    sl_prof_sorted_n = sl_prof_nsyms;
}

static void sl_prof_lookup_pc(uintptr_t pc, const char **out_name,
                              const char **out_loc) {
    pthread_once(&sl_prof_sort_once, sl_prof_sort_init);
    if (pc && sl_prof_sorted && sl_prof_sorted_n > 0) {
        if (sl_preempt_text_hi > sl_preempt_text_lo &&
            (pc < sl_preempt_text_lo || pc >= sl_preempt_text_hi)) {
            *out_name = "<native>";
            *out_loc = "external";
            return;
        }
        size_t lo = 0, hi = sl_prof_sorted_n;
        while (lo < hi) {
            size_t mid = lo + (hi - lo) / 2;
            if (sl_prof_sorted[mid].addr <= pc)
                lo = mid + 1;
            else
                hi = mid;
        }
        if (lo > 0) {
            const sl_prof_sym_entry *e = &sl_prof_sorted[lo - 1];
            if (pc - e->addr < 65536) {
                *out_name = e->name;
                *out_loc = e->loc ? e->loc : "?";
                return;
            }
        }
    }
    *out_name = "<runtime>";
    *out_loc = "runtime";
}

typedef struct {
    char *data;
    size_t len;
    size_t cap;
} sl_pbuf;

static void sl_pbuf_printf(sl_pbuf *b, const char *fmt, ...)
    __attribute__((format(printf, 2, 3)));

static void sl_pbuf_printf(sl_pbuf *b, const char *fmt, ...) {
    va_list ap, ap2;
    va_start(ap, fmt);
    va_copy(ap2, ap);
    int need = vsnprintf(NULL, 0, fmt, ap);
    va_end(ap);
    if (need < 0) {
        va_end(ap2);
        return;
    }
    size_t want = b->len + (size_t)need + 1;
    if (want > b->cap) {
        size_t ncap = b->cap ? b->cap : 512;
        while (ncap < want) ncap *= 2;
        char *nb = (char *)realloc(b->data, ncap);
        if (!nb) {
            va_end(ap2);
            return;
        }
        b->data = nb;
        b->cap = ncap;
    }
    vsnprintf(b->data + b->len, (size_t)need + 1, fmt, ap2);
    va_end(ap2);
    b->len += (size_t)need;
}

static sl_task *sl_rt_idle_waiters, *sl_rt_idle_waiters_tail;

static void sl_rt_idle_wl_push(sl_task *t) {
    t->next = NULL;
    if (sl_rt_idle_waiters_tail)
        sl_rt_idle_waiters_tail->next = t;
    else
        sl_rt_idle_waiters = t;
    sl_rt_idle_waiters_tail = t;
}

static sl_task *sl_rt_idle_wl_pop(void) {
    sl_task *t = sl_rt_idle_waiters;
    if (t) {
        sl_rt_idle_waiters = t->next;
        if (!sl_rt_idle_waiters)
            sl_rt_idle_waiters_tail = NULL;
    }
    return t;
}

static void sl_rt_idle_notify(void) {
    sl_rt_preempt_disable();
    pthread_mutex_lock(&sl_rt_idle_mu);
    sl_task *w;
    while ((w = sl_rt_idle_wl_pop()))
        sl_task_resume(w);
    pthread_mutex_unlock(&sl_rt_idle_mu);
    sl_rt_preempt_enable();
}

/* The calling task is a spawned one (counted in sl_rt_active_spawns):
 * every task but main is -- sl_rt_error's panic path decrements for
 * exactly the same set. */
static int sl_rt_cur_is_spawned(void) {
    sl_task *t = sl_rt_cur();
    return t && !t->is_main;
}

/* proc.active_tasks(): spawned tasks still running, not counting the
 * caller. From main that is every spawned task, as it always was. */
static long long sl_rt_active_others(void) {
    long long n = atomic_load(&sl_rt_active_spawns);
    if (n > 0 && sl_rt_cur_is_spawned())
        n--;
    return n;
}

static void sl_rt_wait_idle(void) {
    int self = sl_rt_cur_is_spawned();
    sl_rt_preempt_disable();
    pthread_mutex_lock(&sl_rt_idle_mu);
    /* Incremented under the lock, before the check: a decrement that
     * lands after the check sees this waiter and notifies, and the
     * notify takes the same lock, so it cannot run before the park. */
    if (self)
        atomic_fetch_add(&sl_rt_idle_spawned_waiters, 1);
    while (atomic_load(&sl_rt_active_spawns) >
           atomic_load(&sl_rt_idle_spawned_waiters)) {
        sl_task *wself = sl_rt_cur();
        sl_task_set_wait(wself, "wait_idle");
        sl_rt_idle_wl_push(wself);
        sl_task_park(&sl_rt_idle_mu);
        pthread_mutex_lock(&sl_rt_idle_mu);
    }
    if (self)
        atomic_fetch_sub(&sl_rt_idle_spawned_waiters, 1);
    pthread_mutex_unlock(&sl_rt_idle_mu);
    sl_rt_preempt_enable();
}
static void sl_task_yield_now(void); /* runtime_pool.c, forward here --
    Tier 11 seventh slice (cooperative preemption): sl_rt_maybe_yield
    below calls it directly, but it's defined for real in RUNTIME_POOL,
    same reason as sl_task_park/sl_task_resume just above. */

/* Re-examined alongside SL_TASK_INITIAL_STACK_SIZE (8KB default,
 * 16KB fat for native-deep calls -- see sl_rt_need_fat_stack).
 * The two cannot be picked independently. This
 * margin is checked only AT a cooperative checkpoint; it must
 * therefore be large enough that nothing which can happen between
 * one checkpoint passing the check and the NEXT one running can
 * reach stack_base first. Two things eat into it:
 *   1. Ordinary un-checkpointed work between two checkpoints (this
 *      codebase's own established risk, present since growable
 *      stacks first landed -- the original tuning here found 2048
 *      insufficient and 8192 robust, against the OLD 65536-byte
 *      stack, across 150+ runs of the standalone growable-stack
 *      spike -- notably BEFORE cooperative preemption v1 added a
 *      checkpoint to every loop back-edge, so today's checkpoints
 *      are considerably denser than what that number was tuned
 *      against).
 *   2. Tier 11 eighth slice, new: the async trampoline's own worst-
 *      case footprint. A signal can land anywhere, including right
 *      after a checkpoint has just barely cleared the margin -- if
 *      it lands deeper still (more un-checkpointed work) with
 *      preempt_disable_depth == 0, the trampoline pushes its full
 *      save block (RFLAGS + 15 GPRs + the 128-byte x86-64 red-zone
 *      skip + two reserved slots + a 512-byte VECTOR area = 784
 *      bytes) plus its own
 *      call chain into sl_preempt_yield -> sl_task_yield_now ->
 *      sl_ctx_switch (each a real stack frame, sl_task_yield_now's
 *      own sl_rt_cur() call included) before the task is safely
 *      parked -- roughly 700-900 bytes by hand-tally, not merely
 *      assumed safe. An underflow here isn't a clean crash: the
 *      stack buffer is an ordinary malloc'd block, so it corrupts
 *      whatever heap memory sits just before it.
 * Raised 1024 -> 2048 when the vector area grew from 256 bytes (16
 * XMM) to 512 (16 YMM): the old margin left roughly 700-900 bytes of
 * headroom against a 528-byte block, and a 784-byte block overruns it.
 * That is not theoretical -- building the larger save block WITHOUT
 * raising this reproduced SIGBUS in 3 of 20 runs of
 * stress_test/concurrent_compute, and raising it returned that to 0.
 * The previous value stayed at 1024 through the validation pass that
 * settled the fat native-deep size at 16384 -- 80 consecutive TLS
 * runs, 6 full test-suite runs, 15 nettest runs, 23
 * stress_test/concurrent_compute runs, and 4 clean UBSan runs, all
 * clean -- including tests/stack_grow, which forces 50,000 levels
 * of checkpointed recursion (many doublings, not just one) and so
 * is this codebase's own most direct exercise of exactly the
 * checkpoint-to-checkpoint window this margin exists to cover.
 * Defined here (not next to sl_task_stack_grow's own definition in
 * runtime_sched.c) because sl_rt_safepoint_enter needs it at its
 * own definition site, same ordering reason as sl_task itself
 * above. */
/* Does this CPU -- and this OS -- support AVX, i.e. are the upper
 * halves of the YMM registers live state that must be preserved across
 * an asynchronous preemption?
 *
 * The async trampoline reads this directly from its assembly. It is a
 * plain byte, written once by sl_cpu_detect() before any worker thread
 * or task exists, and only ever read afterwards, so it needs no
 * synchronisation.
 *
 * Both halves of the test matter. CPUID reports what the SILICON can
 * do; XGETBV reports what the OS has actually enabled in XCR0. An OS
 * that has not enabled YMM state will not preserve it across its own
 * context switches, and executing VEX-encoded instructions there
 * faults. Checking OSXSAVE before XGETBV is likewise required -- XGETBV
 * itself is unavailable without it. */
/* Not static, and marked used: its only reader is the trampoline's
 * assembly, so to the C compiler it is write-only and a file-local
 * symbol would be renamed or discarded outright. */
__attribute__((used)) unsigned char sl_cpu_avx_ok = 0;

static void sl_cpu_detect(void) {
#if defined(__x86_64__)
    unsigned eax, ebx, ecx, edx, xlo, xhi;
    __asm__ volatile("cpuid"
                     : "=a"(eax), "=b"(ebx), "=c"(ecx), "=d"(edx)
                     : "a"(1u), "c"(0u));
    if (!(ecx & (1u << 27)))  /* OSXSAVE: XGETBV is usable at all */
        return;
    if (!(ecx & (1u << 28)))  /* AVX */
        return;
    __asm__ volatile("xgetbv" : "=a"(xlo), "=d"(xhi) : "c"(0u));
    (void)xhi;
    if ((xlo & 0x6u) == 0x6u) /* XMM and YMM state enabled by the OS */
        sl_cpu_avx_ok = 1;
#endif
}

/* A development build (slangc --dev) is compiled at -O0, whose frames are
 * several times bigger (a 21k-line service: 464 functions over 1 KB at -O0,
 * 22 at -O3). On non-glibc Linux (musl, used by static zig cc builds),
 * printf_core (vfprintf.c) allocates a 7,704-byte (0x1e18) stack frame on
 * entry, so an 8 KB initial task stack / 2 KB guard margin overflows the guard
 * page on any printf/snprintf/vsnprintf/fprintf call. Give both builds a
 * 32 KB initial stack and 16 KB guard margin while keeping glibc Linux and
 * macOS at 8192 / 2048. */
#if defined(SL_TSAN) || defined(SL_MEM_TRITIER)
#define SL_TASK_INITIAL_STACK_SIZE 4194304
#elif defined(SL_DEV_BUILD) || (defined(__linux__) && !defined(__GLIBC__))
#define SL_TASK_INITIAL_STACK_SIZE 32768
#else
#define SL_TASK_INITIAL_STACK_SIZE 8192
#endif
#define SL_TASK_FAT_STACK_SIZE 16384
/* dyld -- reached through dlopen when OpenSSL loads a provider -- needs
 * far more stack than OpenSSL's own frames do. Measured, not guessed:
 * tests/crypto fails 0/3 at 8KB and at 16KB, and passes 3/3 at 24KB, so
 * the requirement sits between 16K and 24K on this platform. Set to 64K
 * for margin against a different dyld build or a deeper provider chain,
 * matching SL_TASK_SQL_STACK_SIZE's own choice.
 *
 * Only tasks that actually call into OpenSSL pay it, and only once. */
#define SL_TASK_DYLD_STACK_SIZE 65536
#if defined(SL_DEV_BUILD) || (defined(__linux__) && !defined(__GLIBC__))
#define SL_TASK_GUARD_MARGIN 16384
#else
#define SL_TASK_GUARD_MARGIN 2048
#endif
/* SQLite (sl_sql.c) recurses on query structure, deeper than OpenSSL.
 * On the ungrown 8KB default it hit the very failure the fat stack
 * exists to prevent -- a native chain running off the end of the
 * task's malloc'd stack into the heap, surfacing as an abort() from
 * malloc with no diagnostic, in 13 of 100 runs of tests/sql.
 *
 * This size is DERIVED, not guessed, and it is only safe in company
 * with the sqlite3_limit() calls sl_sql_open makes -- change one and
 * you must re-measure the other. Stack cost measured per query shape
 * (callbacks fired from inside the parser and VDBE, sqlite 3.43.2):
 *
 *   ordinary DDL/insert/select ......  4-8KB
 *   IN list x20000 .................  5.0KB   (not depth-recursive)
 *   recursive CTE, 100k rows .......  6.2KB   (iterative, bounded)
 *   1000 result columns ............  5.0KB
 *   60 chained CTEs / 50 views ..... ~22KB
 *   AND/OR chain ................... ~53 bytes per term
 *   compound SELECT ................ ~640 bytes per term  <-- dominant
 *
 * Deeply nested expressions and subqueries need no budget here: they
 * hit SQLite's own LALR parser stack first and come back as a clean
 * "parser stack overflow" error. Compound SELECT does not, and at
 * SQLite's DEFAULT limit of 500 terms it wants ~325KB -- so stock
 * limits would force a stack far too fat to spawn per connection.
 * sl_sql_open therefore bounds SQLite instead (COMPOUND_SELECT 50,
 * EXPR_DEPTH 400), making the worst legal query measurable: 35,464
 * bytes, for a 1.8x margin inside 64KB. Over-limit queries return a
 * descriptive error through result[_, str] rather than crashing.
 *
 * RSS is why this is 64KB and not the 256KB first tried. A finished
 * task keeps its grown stack (sl_task_grab's freelist reuse), so the
 * cost multiplies by concurrently-live sql tasks -- exactly what a
 * server with many in-flight connections has. Measured on 600 tasks
 * that each touch sql and then park: 65.9MB at 64KB vs 86.2MB at
 * 256KB, and the gap grows linearly with concurrency. (The delta is
 * ~34KB/task rather than the full 192KB because RSS follows pages
 * actually touched, which is the ~35KB worst case above -- but it is
 * real, and it is the reason not to over-allocate "just in case".)
 * A workload with few tasks alive at once shows almost no difference,
 * so this only pays off under the concurrency slang is built for. */
#define SL_TASK_SQL_STACK_SIZE 65536

/* Tier 11 seventh slice (cooperative preemption v1): tunable, not yet
 * empirically tuned beyond a reasonable starting guess (matching Go's
 * own ~10ms pre-1.14 preemption granularity, halved for a smaller,
 * more latency-sensitive pool). SL_PREEMPT_SAMPLE_MASK bounds the
 * steady-state cost of a hot loop's checkpoint to one increment plus
 * one branch for 1023 of every 1024 visits -- only the 1-in-1024
 * sample pays for a clock_gettime call. Env overrides (read once):
 * SLANG_PREEMPT_QUANTUM_MS (default 10), SLANG_PREEMPT_TICK_MS
 * (default 2). IO-bound servers (sub-ms requests) want a longer
 * quantum and slower ticker: fewer SIGUSR1 interruptions per request
 * means less tail jitter, and cooperative park points already yield
 * promptly on IO. */
#define SL_PREEMPT_QUANTUM_DEFAULT_NS 10000000LL
#define SL_PREEMPT_TICK_DEFAULT_NS 2000000LL

/* Called by the preemption ticker (sl_pool.c) on every tick, from its own
 * native thread: periodic work that must not cost a request anything.
 * Set at most once, by a constructor, before main and before any thread
 * exists (sl_time.c's HTTP date). */
static void (*sl_rt_tick_hook)(void) = NULL;
/* SL_DEV_DECL_BEGIN */
#define SL_PREEMPT_SAMPLE_MASK 1023UL

/* 1 where sl_preempt_handler (sl_pool.c) can redirect a running task:
 * there a collection that a thread has not acked stops it by signal
 * (sl_gc_stw_sync), the way the ticker preempts, so a leaf loop that
 * cannot allocate needs no per-iteration poll (codegen's
 * emit_leaf_poll). Elsewhere the handler does nothing and those loops
 * keep polling. Keep in step with the handler's own #if chain. */
#if (defined(__APPLE__) || defined(__linux__)) && \
    (defined(__x86_64__) || defined(__aarch64__))
#define SL_ASYNC_STOP 1
#else
#define SL_ASYNC_STOP 0
#endif
/* SL_DEV_DECL_END */

static inline long long sl_rt_env_ms_ns(_Atomic long long *slot,
                                          const char *name, long long def_ms) {
    long long v = atomic_load_explicit(slot, memory_order_relaxed);
    if (v < 0) {
        const char *e = getenv(name);
        long long ms = e ? atoll(e) : def_ms;
        if (ms < 1) ms = 1;
        if (ms > 1000) ms = 1000;
        v = ms * 1000000LL;
        atomic_store_explicit(slot, v, memory_order_relaxed);
    }
    return v;
}

static long long sl_preempt_quantum_ns(void) {
    static _Atomic long long cached = -1;
    return sl_rt_env_ms_ns(&cached, "SLANG_PREEMPT_QUANTUM_MS", 10);
}

static long long sl_preempt_tick_ns(void) {
    static _Atomic long long cached = -1;
    return sl_rt_env_ms_ns(&cached, "SLANG_PREEMPT_TICK_MS", 2);
}

#define SL_PREEMPT_QUANTUM_NS (sl_preempt_quantum_ns())

/* Not gated on 'time' being imported -- spawn/loops are core language
 * features, so this must exist unconditionally. Mirrors pkg_time's own
 * sl_time_mono exactly; duplicated rather than shared cross-package for
 * the same reason sl_rt_shutdown_hook exists as an indirection instead
 * of a direct call -- a program can use spawn/loops without importing
 * time at all. */
#if defined(__APPLE__)
static _Atomic uint32_t sl_rt_tb_numer = 0;
static uint32_t sl_rt_tb_denom = 1;
static pthread_once_t sl_rt_tb_once = PTHREAD_ONCE_INIT;
static void sl_rt_tb_init(void) {
    mach_timebase_info_data_t tb;
    mach_timebase_info(&tb);
    sl_rt_tb_denom = tb.denom ? tb.denom : 1;
    atomic_store_explicit(&sl_rt_tb_numer, tb.numer ? tb.numer : 1,
                          memory_order_release);
}
#endif

SL_API_INLINE long long sl_rt_monotonic_ns(void) {
#if defined(__APPLE__)
    uint32_t numer = atomic_load_explicit(&sl_rt_tb_numer, memory_order_acquire);
    if (__builtin_expect(numer == 0, 0)) {
        pthread_once(&sl_rt_tb_once, sl_rt_tb_init);
        numer = atomic_load_explicit(&sl_rt_tb_numer, memory_order_acquire);
    }
    uint64_t t = mach_absolute_time();
    uint32_t denom = sl_rt_tb_denom;
    if (__builtin_expect(numer == denom, 1))
        return (long long)t;
    return (long long)(((__uint128_t)t * (uint64_t)numer) / (uint64_t)denom);
#else
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec * 1000000000LL + ts.tv_nsec;
#endif
}

/* Tier 11 seventh slice (cooperative preemption v1): the one shared
 * checkpoint every safepoint of any kind now funnels through -- a
 * call-site or back-edge bracket that has at least one live GC root
 * (via sl_rt_safepoint_enter below, in the SAME relative position its
 * guard-margin-check-then-checkin tail always occupied), AND a loop
 * back-edge with NO live GC roots, which never opens a bracket at all
 * (stmt.c's emit_backedge_enter calls this directly, unconditionally,
 * for ST_WHILE/ST_FOR specifically -- see that file's own comment for
 * why ST_FOR_IN is deliberately excluded from that direct call).
 * Ordering within this function is load-bearing exactly the way it
 * was before extraction: the guard-margin probe must run after sp is
 * already linked into the chain (when called from safepoint_enter --
 * see the comment there), and sl_rt_gc_checkin() must run after the
 * guard-margin probe, so a collection never lands mid-grow. The new
 * preemption sample-check runs last, after both -- a task must never
 * be mid-grow or mid-collection-checkin when it decides to yield. */
/* Takes the task rather than resolving it, so a caller that has
 * already paid for the lookup does not pay again. That matters more
 * than it reads: on Darwin every _Thread_local access is a call
 * through its own TLV descriptor into dyld, and a bracketed
 * safepoint used to make TWO of them -- one in
 * sl_rt_safepoint_enter, one here -- for the same task. A profile of
 * the demo server put sl_rt_maybe_yield at ~72% of the request path
 * with that redundant resolve inside it.
 *
 * Passing t is safe across anything this function does, including a
 * park or a preemption inside sl_task_stack_grow or the yield below:
 * an sl_task* is migration-stable. It is the thread-affine ADDRESS a
 * TLS read returns that goes stale when a task moves worker, never
 * the task pointer itself. */
static inline void sl_rt_stack_and_gc(sl_task *t) {
    {
        char sl_rt_stack_probe;
        if ((uintptr_t)&sl_rt_stack_probe - (uintptr_t)t->stack_base <
            SL_TASK_GUARD_MARGIN)
            sl_task_stack_grow(t);
    }
}

/* Whether the caller is running on t's own stack, rather than on the
 * worker's (sl_rt_call_on_stack) or the scheduler loop's. Growing t's
 * stack is only meaningful, and only safe, from the former. */
static inline int sl_rt_on_task_stack(const sl_task *t) {
    char probe;
    uintptr_t sp = (uintptr_t)&probe;
    uintptr_t lo = (uintptr_t)t->stack_base;
    return sp >= lo && sp < lo + t->stack_size;
}

/* Grow the current task's stack to at least `want` bytes before a
 * native chain that has no slang checkpoint of its own to trigger
 * growth from. Callers pass the size their library actually needs:
 * SL_TASK_FAT_STACK_SIZE for OpenSSL (sl_tls.c),
 * SL_TASK_SQL_STACK_SIZE for SQLite (sl_sql.c). */
SL_API void sl_rt_need_stack(size_t want) {
    sl_task *t = SL_RT_TLS_CUR();
    if (!t || !t->stack_base || !sl_rt_on_task_stack(t))
        return;
    while (t->stack_size < want)
        sl_task_stack_grow(t);
}

/* Room for the native work a safepoint can start, which a task's stack
 * does not have. A safepoint promises SL_TASK_GUARD_MARGIN (2KB) below
 * it, and a collection that begins there runs the whole collector,
 * free() included, on what is left. On macOS x86_64 free() of a block
 * in the small zone (roughly 1KB to 32KB) can need 4.4KB by itself:
 * when a magazine passes its free-space limit, free_small moves a
 * region to the depot and small_free_scan_madvise_free puts a
 * 4KB-per-region array on the stack (1KB on arm64, with 16KB pages).
 * Measured on macOS 15: 4440 bytes deep for one free, against 200-500
 * for every other path. A program that dropped many decoded buffers at
 * once died in the guard page, from a safepoint anywhere.
 *
 * Growing the task's stack first would fix the depth and cost every
 * task that ever collects a doubled stack for the rest of its life.
 * Instead the work runs where a worker has room to spare: its own OS
 * thread stack (SL_RT_OS_STACK, or main's), idle below the
 * sl_rt_native_rsp it switched away from while one of its tasks runs.
 * Nothing else uses that memory then, it is already mapped, and the
 * task's stack is left exactly as it was, so nothing on it moves.
 *
 * Returns that stack's top, or NULL when the caller should run where it
 * is: not on a task, or already off the task's own stack (a nested
 * call, or the scheduler loop itself). The caller holds a preempt
 * bracket from before this call to after the switched-to work returns:
 * a task that migrated between the two would carry one thread's native
 * rsp onto another. The 256 bytes skipped are slack below the saved
 * context block, not needed by the ABI. */
static void *sl_rt_native_stack_top(void) {
#ifdef SL_TSAN
    return NULL;
#endif
    sl_task *t = sl_rt_cur();
    if (!t || !t->stack_base || !sl_rt_on_task_stack(t))
        return NULL;
#ifdef SL_ASAN
    if (!t->asan_nat_size) /* ASan never reported this worker's stack */
        return NULL;
#endif
    uintptr_t n = (uintptr_t)SL_RT_TLS_NATIVE_RSP();
    if (!n)
        return NULL;
    return (void *)((n - 256) & ~(uintptr_t)15);
}

/* malloc (align 0) or aligned_alloc for the collector's own memory --
 * fresh pages, large objects -- run on the worker's stack when called
 * from a task's. Allocating reaches the same deep path freeing does:
 * small_memalign trims its slack through free_small, which can take
 * small_free_scan_madvise_free's 4KB frame (sl_rt_native_stack_top).
 * The kafka client's zstd decoder died there, in sl_gc_page_new, from
 * a task that had 2KB left. One switch per 16KB page or per large
 * block, small next to the call it wraps. The caller holds the preempt
 * bracket, as sl_rt_native_stack_top requires;
 * the request lives on the task's stack, which does not move. */
/* sl_rt_call_on_stack for a task, with AddressSanitizer told of the trip to
 * the worker's native stack and back (SL_ASAN_* above). */
#ifdef SL_ASAN
typedef struct {
    void (*fn)(void *);
    void *arg;
    sl_task *t;
} sl_rt_asan_native_call;

static void sl_rt_asan_native_run(void *p) {
    sl_rt_asan_native_call *c = (sl_rt_asan_native_call *)p;
    __sanitizer_finish_switch_fiber(NULL, NULL, NULL);
    c->fn(c->arg);
    __sanitizer_start_switch_fiber(NULL, c->t->stack_base, c->t->stack_size);
}
#endif

static void sl_rt_call_on_native(void (*fn)(void *), void *arg, void *top) {
#ifdef SL_ASAN
    sl_task *t = sl_rt_cur();
    sl_rt_asan_native_call c = {fn, arg, t};
    void *fake = NULL;
    __sanitizer_start_switch_fiber(&fake, t->asan_nat_bottom, t->asan_nat_size);
    sl_rt_call_on_stack(sl_rt_asan_native_run, &c, top);
    __sanitizer_finish_switch_fiber(fake, NULL, NULL);
#else
    sl_rt_call_on_stack(fn, arg, top);
#endif
}

typedef struct {
    size_t align, size;
    void *out;
} sl_rt_sysalloc_req;

static void sl_rt_sysalloc_run(void *p) {
    sl_rt_sysalloc_req *r = (sl_rt_sysalloc_req *)p;
    r->out = r->align ? aligned_alloc(r->align, r->size) : malloc(r->size);
}

static void *sl_rt_sysalloc(size_t align, size_t size) {
    sl_rt_sysalloc_req r = {align, size, NULL};
    void *top = sl_rt_native_stack_top();
    if (top)
        sl_rt_call_on_native(sl_rt_sysalloc_run, &r, top);
    else
        sl_rt_sysalloc_run(&r);
    return r.out;
}

/* Run an extern fn trampoline on the current OS worker thread's stack
 * (SL_RT_OS_STACK, or main's) instead of the task's 8 KB stack so C
 * libraries with deep recursion or large stack frames cannot overflow
 * the task guard page or corrupt the heap. The task stack stays unmoved
 * (so ptr[T] arguments pointing into a task frame remain valid), and the
 * preempt bracket prevents async preemption or worker migration while
 * executing on this OS thread's native stack. */
SL_API void sl_rt_extern_call(void (*fn)(void *), void *arg) {
    sl_rt_preempt_disable();
    void *top = sl_rt_native_stack_top();
    if (top)
        sl_rt_call_on_native(fn, arg, top);
    else
        fn(arg);
    sl_rt_preempt_enable();
}

/* A slang function whose C frame is big is entered through a thin wrapper
 * that calls this first (see the frame guards in codegen and main.c).
 *
 * The check has to come BEFORE the function's frame exists. Growth is only
 * triggered from inside a safepoint (sl_rt_stack_and_gc), which runs after
 * the frame has been allocated, and a frame bigger than the headroom
 * overflows into the guard page before any safepoint gets there: SIGBUS.
 *
 * How much headroom is enough is not just `frame`. Two more terms:
 *   - SL_TASK_GUARD_MARGIN, so the first safepoint inside the function still
 *     finds the margin the rest of the runtime assumes;
 *   - the probe. On macOS a frame over 4KB is allocated through
 *     ___chkstk_darwin, which probes BELOW the frame's lowest address. Off
 *     the pthread's own stack (every task stack) its loop steps the probe
 *     down a page per remaining page of frame, then restores the full frame
 *     size and subtracts it again: the deepest probe is frame + 4096 per
 *     loop step, up to about twice the frame. Measured: a 4152-byte frame
 *     faulted 8248 bytes below rsp (one step), and a 9592-byte one -- a
 *     600-row list literal at top level -- 17784 bytes below (two steps),
 *     on a stack a flat frame + 4096 had grown to 16KB. So the reserve
 *     adds the frame rounded up to whole pages (sl_rt_frame_probe), which
 *     covers every step the loop can take.
 * Growth relocates the stack (frame pointers, the safepoint chain and every
 * live word that looks like an old-stack address are translated), and this
 * runs from the same kind of place the existing growth points do -- a call
 * site in generated code -- so it is as safe as they are. */
#define SL_TASK_FRAME_PROBE 4096
static size_t sl_rt_frame_probe(size_t frame) {
    size_t pages = (frame + SL_TASK_FRAME_PROBE - 1) / SL_TASK_FRAME_PROBE;
    return (pages ? pages : 1) * SL_TASK_FRAME_PROBE;
}

SL_API void sl_rt_stack_reserve(size_t frame) {
    sl_task *t = SL_RT_TLS_CUR();
    if (!t || !t->stack_base || !sl_rt_on_task_stack(t))
        return;
    size_t want = frame + sl_rt_frame_probe(frame) + SL_TASK_GUARD_MARGIN;
    for (;;) {
        char probe;
        if ((uintptr_t)&probe - (uintptr_t)t->stack_base >= want)
            return;
        sl_task_stack_grow(t);
    }
}

/* Every caller of this is an OpenSSL entry point, and OpenSSL's lazy
 * provider load reaches dlopen -> dyld, which dominates the
 * requirement -- see SL_TASK_DYLD_STACK_SIZE for the measurement.
 * SL_TASK_FAT_STACK_SIZE (16KB) was sized against OpenSSL's OWN frames,
 * back when a stack overflow was silent and this came out looking
 * sufficient. It was not; the guard page is what made that visible. */
SL_API void sl_rt_need_fat_stack(void) {
    sl_rt_need_stack(SL_TASK_DYLD_STACK_SIZE);
}

static inline void sl_rt_preempt_if_due(sl_task *t) {
    long long now = sl_rt_monotonic_ns();
    if (now - t->run_start_ns < SL_PREEMPT_QUANTUM_NS)
        return;
    if (atomic_load_explicit(&sl_global_runq_count, memory_order_relaxed) == 0)
        return;
    sl_task_yield_now();
}

static inline void sl_rt_maybe_yield_t(sl_task *t) {
    sl_rt_stack_and_gc(t);
    if ((++t->yield_check_counter & SL_PREEMPT_SAMPLE_MASK) != 0)
        return;
    sl_rt_preempt_if_due(t);
}

SL_API __attribute__((noinline)) void sl_rt_maybe_yield(void) {
    sl_task *t = sl_rt_cur();
    sl_rt_stack_and_gc(t);
    sl_rt_preempt_if_due(t);
}

/* Tier 12 (leaf-loop poll): sampled-yield half of the per-iteration
 * poll. The generated poll calls this on the 1-in-1024 sample when no
 * collection is requested: it runs only the stack-probe + check-in +
 * preemption sample (via sl_rt_maybe_yield_t), NOT a nested
 * enter/exit. Takes the task the hoisted bracket already resolved, so
 * no second TLS read. */
SL_API_INLINE void sl_rt_poll_yield(sl_task *t) {
    sl_rt_stack_and_gc(t);
    if ((++t->yield_check_counter & SL_PREEMPT_SAMPLE_MASK) != 0)
        return;
    sl_rt_preempt_if_due(t);
}

/* sl_rt_gc_checkin() (now reached via sl_rt_maybe_yield) runs *after*
 * this frame is linked into the chain, not before: every call-site
 * bracket builds its complete roots array -- already-evaluated temps
 * included -- before this function is even called, so a collection
 * that ran before sp were linked in would not yet find those temps
 * reachable through anything. Checking in only once sp is live closes
 * that gap; the cost is that a collection can run one bracket-entry
 * later than a naive 'checkin first' placement would, which is
 * harmless (nothing before this point could have allocated on top of
 * an unrooted value -- that's the entire point of building the array
 * first). sp/roots are raw addresses into the caller's own (soon-to-
 * be-relocated-if-we-grow) stack frame, received as plain pointer
 * PARAMETERS -- once linked into the chain via the assignments below,
 * sl_task_stack_grow's own chain walk (inside sl_rt_maybe_yield) reads
 * and fixes them up correctly (same mechanism as the collector's own
 * root scan); the sp/roots C parameters themselves must never be
 * dereferenced again after a grow, and nothing below does -- only
 * sl_rt_current_task->safepoint_top (itself correctly translated) is
 * read from here on. wrap_safepoint (core.c) never writes back
 * through &_sl_spN/_sl_spN_roots after this call either, confirmed
 * directly before wiring this in. */
SL_API_INLINE void sl_rt_safepoint_enter_s(sl_task *t, sl_safepoint *sp,
                                           void **roots, int nroots) {
    sp->roots = roots;
    sp->nroots = nroots;
    sp->prev = t->safepoint_top;
    /* The record, and the roots array the caller filled, complete before
       the chain points at it. An async preemption stops this task between
       any two instructions and the collector then walks its chain; with
       plain stores gcc sank `sp->nroots = nroots` below the publish
       (sl_task and sl_safepoint cannot alias), so a task preempted in
       between showed a record whose count was stale stack, and the
       collector read that many roots off the end of the stack
       (tests/gc_safepoint_publish). A signal fence emits no instruction:
       it only keeps the compiler's stores in program order, which is all
       a signal on this same thread needs. */
    atomic_signal_fence(memory_order_seq_cst);
    t->safepoint_top = sp;
    sl_rt_maybe_yield_t(t); /* reuse the task the caller resolved -- see
        sl_rt_maybe_yield_t's own comment for why this halves the
        dyld TLS round-trips a bracketed safepoint makes. */
}

SL_API_INLINE void sl_rt_safepoint_enter(sl_safepoint *sp, void **roots,
                                         int nroots) {
    /* see sl_rt_safepoint_exit just below -- same reason, same hazard,
       and reading once here also removes the second TLS round-trip this
       function used to make. */
    sl_rt_safepoint_enter_s(sl_rt_cur(), sp, roots, nroots);
}

/* One sl_rt_cur() read, then the whole pop through that one pointer.
 * The obvious one-liner this replaces --
 *   sl_rt_current_task->safepoint_top = sl_rt_current_task->safepoint_top->prev;
 * -- reads the _Thread_local TWICE, and on Darwin each read is a call
 * into dyld returning a THREAD-AFFINE address (see sl_rt_async_epoch,
 * above). A task async-preempted between either of those calls and the
 * dereference that follows it resumes on a different worker holding
 * the old worker's slot address, and the store at the end then writes
 * THIS task's ->prev into whatever task that worker is now running --
 * over-popping a stranger's safepoint chain while leaving this task's
 * untouched. Both halves of that show up later as the same crash:
 * safepoint_top == NULL on a live task at its own bracket's exit, or
 * sl_gc_collect walking a queued task's chain through a dangling
 * sl_safepoint*. Reading once fixes both -- t is a plain sl_task*,
 * which stays correct across a migration. */
SL_API_INLINE void sl_rt_safepoint_exit_s(sl_task *t) {
    t->safepoint_top = t->safepoint_top->prev;
    /* The mirror of enter's fence: the next bracket that reuses this
       record's stack slot must not have its stores hoisted above the pop,
       or a preempted task's chain would still name the record while it is
       being refilled. */
    atomic_signal_fence(memory_order_seq_cst);
}

SL_API_INLINE void sl_rt_safepoint_exit(void) {
    sl_rt_safepoint_exit_s(sl_rt_cur());
}

/* The current task of a generated slang function, read through
 * sl_rt_cur() at most once per call and kept in the function's own
 * `_sl_self` (codegen declares it NULL at entry). Every bracket used to
 * read it again, twice -- enter and exit -- and on Darwin each read is a
 * call into dyld: about a quarter of a small GraphQL request's time on
 * an Intel Mac, a fifth to a third of a protobuf codec's. A function
 * runs start to finish on one task, whatever worker resumes it, and the
 * sl_task is malloc'd apart from the stack it may grow, so the pointer
 * read once stays right for the whole call (the same reason the two
 * functions above read it once). Lazy, so a function whose path takes
 * no bracket -- a fast path, an early return -- pays no read at all. */
/* SL_DEV_DECL_BEGIN */
#define SL_SELF() (_sl_self ? _sl_self : (_sl_self = sl_rt_cur()))
/* SL_DEV_DECL_END */

/* Tier 11 third slice: a panicking spawned task no longer ends its
 * OS thread (pthread_exit) -- under the worker pool, that thread is
 * meant to keep running future queued tasks. Instead the panic path
 * abandons this task exactly the way a normal completion already
 * does: switch back to whatever sl_rt_native_rsp holds (the worker
 * loop, runtime_pool.c), same argument order as every other
 * 'switch out of the current task' call already in the codebase
 * (%s_entry's own normal-completion switch, sl_task_stack_grow's
 * switch back into a relocated task). Safe from a call-stack-
 * unwinding standpoint for the same reason pthread_exit already
 * was: no runtime-internal lock is ever held across a point where a
 * user-triggered panic can fire -- abandoning the intervening C
 * frames without running any cleanup for them is exactly what
 * already happened before, just via a different mechanism. */
/* The one way a task (or the program) dies of an error: report it, and
 * either hand the message to whoever joins this task or end the process.
 * `detail` is appended verbatim when non-empty -- the bounds-check family
 * passes "(index N, length M)", while panic() and assert() pass nothing,
 * because a message the programmer wrote needs no numbers bolted on. */
SL_API __attribute__((noreturn)) void sl_rt_fail(const char *msg, const char *at, const char *detail) {
    char loc[1024];
    if (at && at[0])
        snprintf(loc, sizeof(loc), "%s at %s", msg, at);
    else
        snprintf(loc, sizeof(loc), "%s", msg);
    const char *sep = (detail && detail[0]) ? " " : "";
    if (!detail)
        detail = "";
    sl_rt_preempt_disable();
    sl_task *t = SL_RT_TLS_CUR(); /* not a bare read: snprintf ran
        above at depth 0 (SL_RT_TLS_ADDR_FN's comment) */
    char sl_fail_here;
    if (t && t->recover &&
        (uintptr_t)&sl_fail_here >= (uintptr_t)t->stack_base &&
        (uintptr_t)&sl_fail_here < (uintptr_t)t->stack_base + t->stack_size) {
        /* Inside a protected call (a joined spawn run in place), and on
           the task's own stack rather than the grower's or a worker's: the
           same report and the same err a joined task's panic gives,
           then back to where the call began. The frames in between are
           abandoned, exactly as a panicking task's are. */
        /* read each time: a static set lazily by whichever task panics
           first was written by two at once (ThreadSanitizer) */
        int quiet_r = getenv("SLANG_TEST_RUNNER") ? 1 : 0;
        if (!(quiet_r && t->join))
            fprintf(stderr, "slang: task panicked: %s%s%s\n", loc, sep, detail);
        /* the frames the jump abandons run their defers and drop what
           they own -- before the failure is recorded, as a task's are
           below; a defer's own panic ends here instead, with its message */
        sl_uw_unwind(t, t->recover->uw_top, 1);
        if (t->join)
            sl_join_fail(t->join, loc);
        sl_recover_jump(t->recover->regs);
    }
    /* Off the task's own stack (the grower's, or a worker's), a frame's
       defers are not run: user code there has no stack to grow into.
       Its locals are still dropped. */
    int own_stack =
        (uintptr_t)&sl_fail_here >= (uintptr_t)t->stack_base &&
        (uintptr_t)&sl_fail_here < (uintptr_t)t->stack_base + t->stack_size;
    if (!t->is_main) {
        /* Under `slangc test` a joined task's panic is the test's failure
           report, and the runner prints it; saying it here too would print
           every failure twice. Only when something is joining: a
           fire-and-forget task's panic has no other place to be seen. */
        int quiet = getenv("SLANG_TEST_RUNNER") ? 1 : 0;
        if (!(quiet && t->join))
            fprintf(stderr, "slang: task panicked: %s%s%s\n", loc, sep, detail);
        /* every frame of the task runs its defers and drops what it
           owns, its spawn trampoline's arguments included -- before the
           joiner is woken, which may read what those defers wrote. A
           defer that panics in turn ends the task from inside this call,
           and its message is the one the joiner gets: the latest, as Go
           reports. */
        sl_uw_unwind(t, NULL, own_stack);
        if (t->join) {
            sl_join_fail(t->join, loc);
            sl_join_task_done(t->join);
            t->join = NULL;
        }
        sl_rt_active_spawns_dec();
        SL_SWITCH_TO_NATIVE(t);
        sl_ctx_switch(&t->rsp, SL_RT_TLS_NATIVE_RSP());
        fprintf(stderr,
                "slang: internal error: task resumed after panic "
                "switch-back\n");
        abort();
    }
    fprintf(stderr, "slang runtime error: %s%s%s\n", loc, sep, detail);
    /* the program ends, but its pending defers run first, as a spawned
       task's do (a file flushed, a lock file removed) */
    if (own_stack)
        sl_uw_unwind(t, NULL, 1);
    exit(1);
}

SL_API __attribute__((noreturn)) void sl_rt_error_at(const char *msg, long long a, long long b,
                           const char *at) {
    char detail[64];
    snprintf(detail, sizeof(detail), "(index %lld, length %lld)", a, b);
    sl_rt_fail(msg, at, detail);
}

/* m[k] with k not in m. Names the key when it is text or a number (a
 * long one cut short: the message is for a person, not a copy of the
 * data) and says how to avoid the panic. The bounds-check wording this
 * replaced ended every such message with "(index 0, length 0)". */
SL_API __attribute__((noreturn)) void sl_rt_map_miss_detail(const char *key, const char *at) {
    char detail[200];
    if (key)
        snprintf(detail, sizeof(detail),
                 "(key %s; check with has(m, k) first)", key);
    else
        snprintf(detail, sizeof(detail), "(check with has(m, k) first)");
    sl_rt_fail("map key not found", at, detail);
}

SL_API __attribute__((noreturn, unused)) void sl_rt_map_miss_str(const char *k, const char *at) {
    char key[64];
    size_t n = k ? strlen(k) : 0;
    if (n > 40)
        snprintf(key, sizeof(key), "\"%.40s...\"", k);
    else
        snprintf(key, sizeof(key), "\"%s\"", k ? k : "");
    sl_rt_map_miss_detail(key, at);
}

SL_API __attribute__((noreturn, unused)) void sl_rt_map_miss_int(long long k, int is_unsigned, const char *at) {
    char key[32];
    if (is_unsigned)
        snprintf(key, sizeof(key), "%llu", (unsigned long long)k);
    else
        snprintf(key, sizeof(key), "%lld", k);
    sl_rt_map_miss_detail(key, at);
}

SL_API __attribute__((noreturn, unused)) void sl_rt_map_miss(const char *at) { sl_rt_map_miss_detail(NULL, at); }

/* panic("...") and a failed assert(cond, "..."). Noreturn: liveness treats
 * a panic call like exit(), so `guard let x = r else { panic("..."); }`
 * leaves scope the way the guard requires. */
SL_API __attribute__((noreturn)) void sl_rt_panic(const char *msg, const char *at) {
    sl_rt_fail(msg ? msg : "panic", at, "");
}

SL_API __attribute__((noreturn)) void sl_rt_error(const char *msg, long long a, long long b) {
    sl_rt_error_at(msg, a, b, "");
}

/* SL_DEV_DECL_BEGIN */
typedef struct sl_arena {
    char *base;
    size_t cap;
    size_t used;
} sl_arena;
/* SL_DEV_DECL_END */

#define SL_ARENA_FL_MAX 64
#define SL_ARENA_FL_BYTES (1024 * 1024)

typedef struct sl_arena_chunk {
    struct sl_arena_chunk *next;
    size_t cap;
} sl_arena_chunk;

static sl_arena_chunk *sl_arena_fl;
static int sl_arena_fl_n;
static size_t sl_arena_fl_bytes;
static pthread_mutex_t sl_arena_fl_mu = PTHREAD_MUTEX_INITIALIZER;

static sl_arena_chunk *sl_arena_chunk_get(size_t n) {
    sl_arena_chunk *c = NULL;
    sl_rt_preempt_disable();
    pthread_mutex_lock(&sl_arena_fl_mu);
    sl_arena_chunk **pp = &sl_arena_fl;
    sl_arena_chunk *it = sl_arena_fl;
    while (it) {
        if (it->cap >= n) {
            *pp = it->next;
            sl_arena_fl_n--;
            sl_arena_fl_bytes -= it->cap;
            c = it;
            break;
        }
        pp = &it->next;
        it = it->next;
    }
    pthread_mutex_unlock(&sl_arena_fl_mu);
    sl_rt_preempt_enable();
    if (c)
        return c;
    sl_rt_preempt_disable();
    c = (sl_arena_chunk *)malloc(sizeof(sl_arena_chunk) + n);
    sl_rt_preempt_enable();
    if (!c)
        return NULL;
    c->next = NULL;
    c->cap = n;
    return c;
}

static void sl_arena_chunk_put(sl_arena_chunk *c) {
    if (!c)
        return;
    sl_rt_preempt_disable();
    pthread_mutex_lock(&sl_arena_fl_mu);
    if (sl_arena_fl_n < SL_ARENA_FL_MAX &&
        sl_arena_fl_bytes + c->cap <= SL_ARENA_FL_BYTES) {
        c->next = sl_arena_fl;
        sl_arena_fl = c;
        sl_arena_fl_n++;
        sl_arena_fl_bytes += c->cap;
        pthread_mutex_unlock(&sl_arena_fl_mu);
        sl_rt_preempt_enable();
        return;
    }
    pthread_mutex_unlock(&sl_arena_fl_mu);
    /* free stays inside the bracket: a large chunk takes the allocator's
     * large-block lock, and a task preempted holding it deadlocked the
     * next thread to allocate (todo.md, "a task preempted inside free()
     * deadlocked the allocator"). */
    free(c);
    sl_rt_preempt_enable();
}

SL_API sl_arena sl_arena_new(long long cap) {
    sl_arena a;
    if (cap < 1)
        sl_rt_error("arena capacity must be positive", cap, 0);
    sl_arena_chunk *c = sl_arena_chunk_get((size_t)cap);
    if (!c)
        sl_rt_error("arena allocation failed", cap, 0);
    a.cap = (size_t)cap;
    a.used = 0;
    a.base = (char *)(c + 1);
    return a;
}

SL_API void *sl_arena_alloc(sl_arena *a, size_t n, size_t align) {
    size_t pad;
    if (!a || !a->base)
        sl_rt_error("use of an uninitialized arena", 0, 0);
    if (align < 1)
        align = 1;
    pad = (align - (a->used % align)) % align;
    if (a->used + pad + n > a->cap)
        sl_rt_error("arena out of memory", (long long)(a->used + pad + n),
                    (long long)a->cap);
    a->used += pad;
    {
        void *p = a->base + a->used;
        a->used += n;
        return p;
    }
}

SL_API void sl_arena_reset(sl_arena *a) {
    if (a)
        a->used = 0;
}

/* Bytes still available before the next allocation would panic. A caller
 * that might exceed the arena checks this and falls back instead of
 * finding out by crashing the task -- there was no way to ask this from
 * slang before, which is what made arena-backed assembly unsafe to use
 * for anything whose size isn't known to fit ahead of time. */
SL_API long long sl_arena_left(sl_arena *a) {
    if (!a || !a->base)
        return 0;
    if (a->used >= a->cap)
        return 0;
    return (long long)(a->cap - a->used);
}

SL_API void sl_arena_free(sl_arena *a) {
    if (!a || !a->base)
        return;
    sl_arena_chunk_put(((sl_arena_chunk *)a->base) - 1);
    a->base = NULL;
    a->cap = 0;
    a->used = 0;
}

/* SL_DEV_DECL_BEGIN */
typedef struct sl_wire {
    unsigned char *ptr;
    long long len;
} sl_wire;

typedef int64_t sl_until;

#define SL_FAULT_TIMEOUT 1
#define SL_FAULT_RESET   2
#define SL_FAULT_CLOSED  3
#define SL_FAULT_IO      4
#define SL_FAULT_REFUSED 5

typedef struct sl_fault {
    int kind;
    const char *detail;
    const char *op;
    int code;
} sl_fault;

typedef struct sl_peer {
    uint32_t addr;
    uint16_t port;
} sl_peer;

typedef struct sl_trip {
    _Atomic int down;
} sl_trip;

/* `tls` is NULL for plain TCP. Once `tls_accept` has run it is the
 * connection's TLS session (sl_tls.c), and every send and recv on the
 * link goes through it; the plain path pays one NULL test.
 *
 * `role` is SL_LINK_WHOLE until `split()`: then the link it was called on
 * is the connection's reader (SL_LINK_READER) and the link split()
 * returned its writer (SL_LINK_WRITER), on a dup of the fd. Each half owns
 * its own fd number, so neither can ever write to a number the other
 * closed and the kernel reused; the reader's free shuts the connection
 * down for both. */
#define SL_LINK_WHOLE  0
#define SL_LINK_READER 1
#define SL_LINK_WRITER 2

typedef struct sl_link {
    int fd;
    int live;
    void *tls;
    int role;
} sl_link;
/* SL_DEV_DECL_END */

SL_API long long sl_now_ns(void) {
    return sl_rt_monotonic_ns();
}

SL_API sl_until sl_until_of(long long abs_ns) { return (sl_until)abs_ns; }
SL_API sl_until sl_until_never(void) { return 0; }
SL_API int sl_until_hit(sl_until u) {
    return u != 0 && sl_now_ns() >= u;
}
/* The earlier of two deadlines; never (0) is later than any instant. */
SL_API sl_until sl_until_min(sl_until a, sl_until b) {
    if (a == 0) return b;
    if (b == 0) return a;
    return a < b ? a : b;
}

SL_API sl_fault sl_fault_make(int kind, const char *d) {
    sl_fault f;
    f.kind = kind;
    f.detail = d ? d : "";
    f.op = "";
    f.code = 0;
    return f;
}
SL_API sl_fault sl_fault_op(int kind, int code, const char *op) {
    sl_fault f;
    f.kind = kind;
    f.detail = "";
    f.code = code;
    f.op = op ? op : "";
    switch (kind) {
    case SL_FAULT_TIMEOUT: f.detail = "timeout"; break;
    case SL_FAULT_RESET: f.detail = "reset"; break;
    case SL_FAULT_CLOSED: f.detail = "closed"; break;
    case SL_FAULT_REFUSED: f.detail = "refused"; break;
    default: f.detail = "io"; break;
    }
    return f;
}
SL_API sl_fault sl_fault_timeout(void) {
    return sl_fault_make(SL_FAULT_TIMEOUT, "timeout");
}
SL_API sl_fault sl_fault_reset(void) {
    return sl_fault_make(SL_FAULT_RESET, "reset");
}
SL_API sl_fault sl_fault_closed(void) {
    return sl_fault_make(SL_FAULT_CLOSED, "closed");
}
SL_API sl_fault sl_fault_io(void) {
    return sl_fault_make(SL_FAULT_IO, "io");
}
SL_API sl_fault sl_fault_refused(void) {
    return sl_fault_make(SL_FAULT_REFUSED, "refused");
}
SL_API int sl_fault_kind(sl_fault f) { return f.kind; }
SL_API int sl_fault_eq(sl_fault a, sl_fault b) { return a.kind == b.kind; }
SL_API int sl_fault_code(sl_fault f) { return f.code; }
SL_API const char *sl_fault_opof(sl_fault f) { return f.op ? f.op : ""; }

SL_API sl_peer sl_peer_v4(long long a, long long b, long long c, long long d,
                          long long port) {
    sl_peer p;
    p.addr = ((uint32_t)(a & 255) << 24) | ((uint32_t)(b & 255) << 16) |
             ((uint32_t)(c & 255) << 8) | (uint32_t)(d & 255);
    p.port = (uint16_t)port;
    return p;
}
SL_API int sl_peer_port(sl_peer p) { return (int)p.port; }
SL_API int sl_peer_eq(sl_peer a, sl_peer b) {
    return a.addr == b.addr && a.port == b.port;
}

SL_API sl_trip *sl_trip_new(void) {
    sl_trip *t = (sl_trip *)malloc(sizeof(sl_trip));
    if (!t)
        sl_rt_error("trip allocation failed", 0, 0);
    atomic_init(&t->down, 0);
    return t;
}
SL_API void sl_trip_pull(sl_trip *t) {
    if (!t)
        return;
    atomic_store_explicit(&t->down, 1, memory_order_release);
    if (sl_rt_io_kick_hook)
        sl_rt_io_kick_hook();
}
SL_API int sl_trip_down(sl_trip *t) {
    return t && atomic_load_explicit(&t->down, memory_order_acquire);
}

SL_API sl_wire sl_wire_make(unsigned char *p, long long n) {
    sl_wire w;
    w.ptr = p;
    w.len = n;
    return w;
}
SL_API int sl_wire_at(sl_wire w, long long i, const char *at) {
    if (i < 0 || i >= w.len)
        sl_rt_error_at("wire index out of bounds", i, w.len, at);
    return (int)w.ptr[i];
}
SL_API void sl_wire_set(sl_wire w, long long i, unsigned char v) {
    if (i < 0 || i >= w.len)
        sl_rt_error("wire index out of bounds", i, w.len);
    w.ptr[i] = v;
}
SL_API sl_wire sl_wire_slice(sl_wire w, long long s, long long e) {
    if (s < 0)
        s = 0;
    if (e > w.len)
        e = w.len;
    if (e < s)
        e = s;
    sl_wire r;
    r.ptr = w.ptr + s;
    r.len = e - s;
    return r;
}

/* wire_put: the bulk-copy-into-wire primitive that never existed before
 * this -- every str into a wire used to be a byte-at-a-time slang loop.
 * (wire_put_bytes, the sl_bytes counterpart, is in sl_containers.c,
 * emitted after this file -- sl_bytes isn't defined yet here.) Writes
 * only what fits from `off`, returns the count actually written so a
 * caller sizing then filling in two passes (the http write path) can
 * size and fill with the same numbers, or notice a mismatch. off outside
 * the wire, or a non-positive room, writes nothing and returns 0 -- never
 * a panic; a bulk copy that can silently write short is safer here than
 * one that aborts the task, since the caller already checked capacity to
 * get a wire this size in the first place and a mismatch means a bug in
 * that accounting, not a hostile input. */
SL_API long long sl_wire_put(sl_wire w, long long off, const char *s) {
    long long room, n;
    if (!s || off < 0 || off > w.len)
        return 0;
    room = w.len - off;
    /* A zero-room wire is http's sizing pass: nothing to copy, so the
     * string is not measured here (the caller adds len(s) itself). */
    if (room == 0)
        return 0;
    n = (long long)strlen(s);
    if (n > room)
        n = room;
    if (n > 0)
        memcpy(w.ptr + off, s, (size_t)n);
    return n;
}

SL_API sl_link sl_link_from_fd(int fd) {
    sl_link l;
    l.fd = fd;
    l.live = fd >= 0;
    l.tls = NULL;
    l.role = SL_LINK_WHOLE;
    return l;
}
/* Set by sl_tls.c, which is spliced in only for programs that use TLS:
 * a link can only carry a session once that code has run, so a plain
 * program never calls through it and never links OpenSSL. It releases
 * the link's share of the session and closes the link's fd. */
static void (*sl_link_tls_free_fn)(sl_link *l);
/* Set by the reactor (sl_net.c, spliced in only when something waits on an
 * fd): called before close(2) of a fd it may hold a persistent
 * registration for (sl_reactor_forget). NULL without a reactor. */
static void (*sl_rt_fd_forget_hook)(int fd);
SL_API void sl_link_free(sl_link *l) {
    if (!l || !l->live)
        return;
    if (l->tls) {
        sl_link_tls_free_fn(l);
    } else {
        /* A writer may still hold a dup of this fd: closing ours alone
           would leave the connection open, so the reader ends it. */
        if (l->role == SL_LINK_READER)
            shutdown(l->fd, SHUT_RDWR);
        if (sl_rt_fd_forget_hook)
            sl_rt_fd_forget_hook(l->fd);
        close(l->fd);
    }
    l->tls = NULL;
    l->live = 0;
    l->fd = -1;
}

