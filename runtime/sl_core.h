/* What sl_core.c gives the rest of the program: its types, macros and
 * prototypes. Read before sl_core.c itself, and by every unit of a split --dev
 * build (emit_runtime_file, src/codegen/program.c). */
#ifndef SL_CORE_H
#define SL_CORE_H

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

/* The sanitizer switches change sl_task's layout, so a split --dev build's
 * units must see them as the runtime does: they go in the common header. */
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

SL_API void sl_rt_active_spawns_inc(void);
SL_API void sl_rt_active_spawns_dec(void);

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

/* A scheduled task (runtime/sl_sched.c has the rest of that
 * machinery -- context switch, growable stack, grow-and-relocate;
 * runtime/sl_pool.c the scheduler). Defined here rather than there
 * because the inline checkpoint helpers below need sl_task's COMPLETE
 * type at their own definition site, and sl_sched.c is emitted much
 * later -- a plain ordering requirement, not a change of ownership. */
typedef struct sl_task {
    void *stack_base;   /* 16-byte-aligned usable base -- may NOT be
                           what malloc() actually returned; see
                           raw_base below */
    void *raw_base;     /* the mmap() base for the current stack --
                           sl_stack_unmap() THIS, never stack_base
                           directly. stack_base sits ONE GUARD PAGE
                           above it (sl_stack_map, sl_sched.c), so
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
    int grows_seen;
    struct sl_task *next;    /* primitive wait-list link, sl_pool.c */
    struct sl_task *wq_prev; /* the reactor's waiter list is doubly linked
                                (sl_net.c), so a ready task leaves it
                                in O(1); `next` is its forward link */
    int on_wq;               /* on a reactor waiter list now */
    _Atomic int stack_pinned; /* waiters on this stack that another thread
                                 can reach (sl_wl_push to the end of
                                 sl_waiter_wake): its stack must not move
                                 under them (sl_stack_fault_grow) */
    sl_t2_arena t2_arena;    /* Tier 2 per-task bump-pointer arena */
    int wait_fd;             /* the (fd, direction) of its reactor wait, */
    int wait_rw;             /* so leaving by deadline frees its slot */
    int wait_closed;         /* its fd was closed while it waited */
    struct sl_task *runq_link; /* striped run-queue link -- never aliases
                                 next: a task is queued XOR parked. */
    void *entry_arg;
    unsigned char entry_arg_store[64];
    int entry_arg_owned;
    int is_main;             /* Task-scoped (not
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
    int parked;              /* set by sl_task_park (sl_pool.c)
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
                                the parked registry (via this field)
                                at the same time. */
    struct sl_task *parked_prev; /* the other half of parked_next, so a
                                resume unlinks in O(1): the walk it
                                replaced ran under the one registry
                                lock every park took, once per resume
                                over every parked task -- at 512
                                connections that walk halved point's
                                throughput. */
    int on_parked;              /* on sl_parked now */
    long long sleep_deadline_ns; /* Monotonic-ns
                                absolute wake time -- meaningful only
                                while this task is linked into
                                sl_time_sleepers (pkg_time/runtime.c)
                                via `next`, exactly like park_mu is
                                meaningful only while parked. */
    long long io_deadline_ns; /* absolute mono-ns; 0 means none.
                                meaningful while parked on the net
                                reactor wait list. */
    long long run_start_ns;  /* (preemption) monotonic time this task's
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
    int preempted;           /* set by sl_task_yield_now (sl_pool.c)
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
    _Atomic int preempt_disable_depth; /* 0 = safe to async-preempt
                                this task right now. Incremented by
                                sl_preempt_handler as part of a
                                successful PC rewrite (before it
                                returns) and decremented by the
                                trampoline's own tail, as the LAST
                                register-safe instant before its final
                                jmp -- not any earlier, which still
                                leaves a real, if narrow, re-entrancy
                                window (see sl_preempt_trampoline_end,
                                sl_sched.c). Bracketed by every runtime
                                function that needs it (sl_alloc,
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
                                window of its own (see
                                sl_task_stack_init), closed the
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
    void *async_orig_pc;      /* stashed by sl_preempt_handler before
                                rewriting the interrupted PC; read back
                                by the trampoline on resume, via a
                                %rsp-relative effective address, never
                                through a register (see
                                sl_sched.c). */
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
     * sl_containers.c), or NULL: where a panic returns to instead of
     * ending the task. It points into this task's own stack, so
     * sl_task_grower_entry translates it when the stack moves. */
    struct sl_recover *recover;
    int in_callback;            /* callbacks running, with C's frames under
                                   them (sl_callback.c): it cannot switch */
    struct sl_cb_fail *cb_fail; /* a callback's panic, for when C returns */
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
    void *join;
    int preempt_depth;
    int in_c; /* a callback's: the frames are on whatever stack C runs on */
    sl_uw_frame *uw_top; /* where a panic's unwinding stops */
} sl_recover;

/* sl_sched.c's asm: save returns 0, and returns 1 a second time
 * when sl_recover_jump(regs) is called. */
__attribute__((returns_twice)) int sl_recover_save(void **regs);
__attribute__((noreturn)) void sl_recover_jump(void **regs);

SL_API_DECL _Thread_local sl_task *sl_rt_current_task;

/* Gated on __OPTIMIZE__, and that gate is a correctness statement
 * rather than a micro-optimization. The hazard IS the optimizer: at
 * -O0 the compiler emits the _tlv_get_addr call and the load afresh
 * on every iteration already, so the plain read is correct there and
 * the barrier would buy nothing. It is not free, either -- when
 * sl_rt_cur ran at every (since removed) safepoint enter and exit,
 * forcing an un-inlinable call there measured 10-15% slower on
 * stress_test/programs/worker_fanout at -O0, which is what --dev
 * builds compile at. Paying that at -O0 to fix a bug that cannot occur
 * at -O0 would be a straight loss, so the plain read stays there and the
 * barrier appears only where the hoist it defeats is possible. */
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
 * read -- the very overhead this gate exists to avoid. Expanding to the bare read makes the -O0 path byte-for-byte
 * what it was before this accessor existed. */
#define SL_RT_TLS_CUR() (sl_rt_current_task)
#define SL_RT_TLS_SET_CUR(t) (sl_rt_current_task = (t))
#endif

SL_API_INLINE sl_task *sl_rt_cur(void);
SL_API_INLINE void sl_rt_preempt_disable(void);
SL_API_INLINE void sl_rt_preempt_enable(void);
SL_API_INLINE void sl_env_lock(void);
SL_API_INLINE void sl_env_unlock(void);
SL_API_INLINE char *sl_env_copy(const char *name);
SL_API_DECL _Thread_local void *sl_rt_native_rsp;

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

#ifndef SL_TSAN
#define SL_TSAN_ACQUIRE(t) ((void)(t))
#define SL_TSAN_RELEASE(t) ((void)(t))
#define SL_TSAN_SWITCH_TO_TASK(t) ((void)(t))
#define SL_TSAN_SWITCH_TO_NATIVE(t) ((void)(t))

#endif
/* AddressSanitizer's fiber protocol: __sanitizer_start_switch_fiber names
 * the stack about to be entered, __sanitizer_finish_switch_fiber runs first
 * thing on it. A task records the native stack it came from each time it is
 * switched in (t is reached through the task, not thread-local storage, so a
 * task resumed on another worker records that worker's). */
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

/* Every switch between a task and a worker's native stack, for both
 * sanitizers. */
#define SL_SWITCH_TO_TASK(t) do { SL_TSAN_SWITCH_TO_TASK(t); \
                                  SL_ASAN_TO_TASK(t); } while (0)
#define SL_SWITCH_TO_NATIVE(t) do { SL_TSAN_SWITCH_TO_NATIVE(t); \
                                    SL_ASAN_TO_NATIVE(t); } while (0)

void sl_ctx_switch(void **old_rsp_slot, void *new_rsp);

/* Profiling symbol table populated once by main() in generated C. Uses a
 * generic function pointer type in the static table so PIC/PIE relocations
 * compile cleanly under C11 -Wall -Wextra without object-cast warnings. */
typedef void (*sl_fn_ptr)(void);
typedef struct sl_fn_sym {
    sl_fn_ptr addr;
    const char *name;
    const char *loc;
} sl_fn_sym;

SL_API_DECL const sl_fn_sym *sl_prof_syms;
SL_API_DECL size_t sl_prof_nsyms;

#define SL_PREEMPT_SAMPLE_MASK 1023UL

/* 1 where sl_preempt_handler (sl_pool.c) can redirect a running task:
 * there the ticker preempts a long-running loop by signal, so a leaf
 * loop needs no per-iteration poll (codegen's emit_leaf_poll). Elsewhere the handler does nothing and those loops
 * keep polling. Keep in step with the handler's own #if chain. */
#if (defined(__APPLE__) || defined(__linux__)) && \
    (defined(__x86_64__) || defined(__aarch64__))
#define SL_ASYNC_STOP 1
#else
#define SL_ASYNC_STOP 0
#endif

SL_API_INLINE long long sl_rt_monotonic_ns(void);
SL_API int sl_rc_slot_is_local(const void *slot);
SL_API void sl_rt_need_stack(size_t want);
SL_API void sl_rt_extern_call(void (*fn)(void *), void *arg);
SL_API void sl_rt_stack_reserve(size_t frame);
SL_API void sl_rt_need_fat_stack(void);
SL_API __attribute__((noinline)) void sl_rt_maybe_yield(void);
SL_API_INLINE void sl_rt_poll_yield(sl_task *t);
SL_API_INLINE void sl_rt_checkpoint_s(sl_task *t);
SL_API_INLINE void sl_rt_checkpoint(void);
SL_API_INLINE void sl_rt_stack_check(sl_task *t);

/* The current task of a generated slang function, read through
 * sl_rt_cur() at most once per call and kept in the function's own
 * `_sl_self` (codegen declares it NULL at entry). The removed safepoint
 * brackets used to read it again, twice -- enter and exit -- and on
 * Darwin each read is a call into dyld: about a quarter of a small GraphQL request's time on
 * an Intel Mac, a fifth to a third of a protobuf codec's. A function
 * runs start to finish on one task, whatever worker resumes it, and the
 * sl_task is malloc'd apart from the stack it may grow, so the pointer
 * read once stays right for the whole call. Lazy, so a function whose path
 * takes no checkpoint -- a fast path, an early return -- pays no read at
 * all. */
#define SL_SELF() (_sl_self ? _sl_self : (_sl_self = sl_rt_cur()))
/* A task's stack grows when it runs into its guard page (sl_stack_fault_grow,
 * sl_pool.c), so a slang function needs no check on entry -- except under
 * ASan and TSan, which install their own fault handlers in place of the
 * runtime's: there every function but a leaf checks on entry
 * (sl_rt_stack_check), which costs a task lookup a call. A library installs
 * no handlers either: the process belongs to the program that loaded it. */
#if defined(__SANITIZE_ADDRESS__) || defined(SL_TSAN) || defined(SL_LIB)
#define SL_STACK_ENTRY_CHECKS 1
#elif defined(__has_feature)
#if __has_feature(address_sanitizer)
#define SL_STACK_ENTRY_CHECKS 1
#endif
#endif
#ifdef SL_STACK_ENTRY_CHECKS
#define SL_STACK_ENTRY_CHECK() sl_rt_stack_check(SL_SELF())
#else
#define SL_STACK_ENTRY_CHECK() ((void)0)
#endif

SL_API __attribute__((noreturn)) void sl_rt_fail(const char *msg,
    const char *at, const char *detail);
SL_API __attribute__((noreturn)) void sl_rt_error_at(const char *msg,
    long long a, long long b, const char *at);
SL_API __attribute__((noreturn)) void sl_rt_map_miss_detail(const char *key,
    const char *at);
SL_API __attribute__((noreturn, unused)) void sl_rt_map_miss_str(const char *k,
    const char *at);
SL_API __attribute__((noreturn, unused)) void sl_rt_map_miss_int(long long k,
    int is_unsigned, const char *at);
SL_API __attribute__((noreturn, unused)) void sl_rt_map_miss(const char *at);
SL_API __attribute__((noreturn)) void sl_rt_panic(const char *msg,
    const char *at);
SL_API __attribute__((noreturn)) void sl_rt_error(const char *msg, long long a,
    long long b);

typedef struct sl_arena {
    char *base;
    size_t cap;
    size_t used;
} sl_arena;

SL_API sl_arena sl_arena_new(long long cap);
SL_API void *sl_arena_alloc(sl_arena *a, size_t n, size_t align);
SL_API void sl_arena_reset(sl_arena *a);
SL_API long long sl_arena_left(sl_arena *a);
SL_API void sl_arena_free(sl_arena *a);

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
    /* May be OpenSSL's own text: only ever copied out (sl_fault_str), never
       handed to slang as a str (sl_str_is_rc). */
    const char *detail;
    const char *op; /* a literal */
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

SL_API long long sl_now_ns(void);
SL_API sl_until sl_until_of(long long abs_ns);
SL_API sl_until sl_until_never(void);
SL_API int sl_until_hit(sl_until u);
SL_API sl_until sl_until_min(sl_until a, sl_until b);
SL_API sl_fault sl_fault_make(int kind, const char *d);
SL_API sl_fault sl_fault_op(int kind, int code, const char *op);
SL_API sl_fault sl_fault_timeout(void);
SL_API sl_fault sl_fault_reset(void);
SL_API sl_fault sl_fault_closed(void);
SL_API sl_fault sl_fault_io(void);
SL_API sl_fault sl_fault_refused(void);
SL_API int sl_fault_kind(sl_fault f);
SL_API int sl_fault_eq(sl_fault a, sl_fault b);
SL_API int sl_fault_code(sl_fault f);
SL_API const char *sl_fault_opof(sl_fault f);
SL_API sl_peer sl_peer_v4(long long a, long long b, long long c, long long d,
    long long port);
SL_API int sl_peer_port(sl_peer p);
SL_API int sl_peer_eq(sl_peer a, sl_peer b);
SL_API sl_trip *sl_trip_new(void);
SL_API void sl_trip_pull(sl_trip *t);
SL_API int sl_trip_down(sl_trip *t);
SL_API sl_wire sl_wire_make(unsigned char *p, long long n);
SL_API int sl_wire_at(sl_wire w, long long i, const char *at);
SL_API void sl_wire_set(sl_wire w, long long i, unsigned char v);
SL_API sl_wire sl_wire_slice(sl_wire w, long long s, long long e);
SL_API long long sl_wire_put(sl_wire w, long long off, const char *s);
SL_API sl_link sl_link_from_fd(int fd);
SL_API void sl_link_free(sl_link *l);

#endif
