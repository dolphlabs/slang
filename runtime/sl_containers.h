/* What sl_containers.c gives the rest of the program: its types, macros and
 * prototypes. Read before sl_containers.c itself, and by every unit of a split --dev
 * build (emit_runtime_file, src/codegen/program.c). */
#ifndef SL_CONTAINERS_H
#define SL_CONTAINERS_H

/* ---- wait lists -----------------------------------------------------
 *
 * A blocked party is represented by an sl_waiter NODE rather than by
 * the sl_task itself. The node lives on the blocked task's own C stack,
 * which is alive for exactly as long as that task stays parked inside
 * the call that pushed it.
 *
 * The old shape linked tasks directly through sl_task.next. That field
 * is also the run queue's link, so a task could only ever be on ONE
 * list -- an invariant the previous version of this file documented at
 * length, and which `select` cannot live with: it needs one task
 * waiting on N channels at once.
 *
 * Moving the link into the node has a second effect worth naming, since
 * the comments below used to turn on it. chan no longer writes
 * sl_task.next at all, so the specific async-preemption hazard those
 * comments describe -- a signal landing between the list push and the
 * park, redirecting through sl_worker_after_switch, which pushes the
 * SAME task onto the run queue by overwriting the very ->next link the
 * push just set -- is structurally gone for channels. The preempt
 * brackets stay: they also cover the park transition itself, which is a
 * separate hazard with its own history (see sl_task_park), and
 * sl_rt_cur() is still mandatory across a park because the task resumes
 * on whichever worker dequeues it.
 *
 * Two rules keep the stack-allocated nodes safe:
 *
 *   1. Every read or write of a node happens under the owning
 *      channel's (or mutex's) lock.
 *   2. A waker must not touch a node after resuming it. The resumed
 *      task can return from the parking call on another worker
 *      immediately and take its stack frame -- node included -- with
 *      it. Pop first, resume last, never look again.
 */
struct sl_select;

typedef struct sl_waiter {
    struct sl_waiter *next;
    sl_task *task;
    struct sl_select *sel; /* NULL for a plain chan_send/chan_recv or a
                              mutex_lock; set when this node is one arm
                              of a select (see sl_select_run) */
} sl_waiter;

/* ---- chan[T]: bounded, thread-safe queue for 'spawn'ed tasks ---- */

typedef struct {
    unsigned char *buf;
    size_t elemsz;
    int cap, head, count, closed;
    int elem_is_ptr;
    pthread_mutex_t mu;
    sl_waiter *send_waiters, *send_waiters_tail; /* parties parked
        waiting for buffer space, oldest first */
    sl_waiter *recv_waiters, *recv_waiters_tail; /* same, for parties
        parked waiting for data */
} sl_chan;

/* A container's flag for its slots (elem_is_ptr, key_is_ptr, val_is_ptr),
 * set by the compiler (elem_trace_flag). SL_ELEM_RC and SL_ELEM_VAL + i
 * (below) are the kinds that hold references; the compiler still emits 1
 * (pointers, kind unknown), SL_ELEM_NOPTR (proved to hold none: numbers,
 * bool, enums and value structs of those) or 0 (unknown) for slots that
 * hold none, and all three mean the same at run time: nothing to retain
 * or drop. SL_ELEM_RC_CYCLIC is SL_ELEM_RC in a list or map that can be
 * part of a reference cycle, and SL_ELEM_RC_TRACED in one that can only be
 * through a channel or a join (sl_container_flags). */
#define SL_ELEM_NOPTR 2
#define SL_ELEM_RC    3
#define SL_ELEM_RC_CYCLIC 4
#define SL_ELEM_RC_TRACED 5

SL_API void sl_drop_chan(void *p);
SL_API sl_chan *sl_chan_new(size_t elemsz, int cap, int elem_is_ptr);

/* The select bookkeeping a waiter points at. Lives on the selecting
 * task's own stack, like the nodes themselves. */
typedef struct sl_select {
    pthread_mutex_t mu;
    int woken;  /* some channel has claimed this select; at most one may */
    int parked; /* the task has actually switched out, so resuming it is
                   legal -- see sl_select_run for why this is separate */
    sl_task *task;
} sl_select;

SL_API void sl_chan_send(sl_chan *c, const void *val);
SL_API int sl_chan_recv(sl_chan *c, void *out);
SL_API void sl_chan_close(sl_chan *c);

/* ---- mutex: task-level mutual exclusion ----------------------------
 *
 * A pthread_mutex_t protects sl_mutex's OWN fields for microseconds at
 * a time; it is not the lock slang code holds. Holding a real pthread
 * lock across user code would block the WORKER THREAD, and with M:N
 * green threads that starves every other task queued behind it -- the
 * same reason chan parks instead of using a condvar. So a contended
 * lock parks the task (sl_task_park) and the unlocker hands the worker
 * back to the run queue.
 *
 * Deliberately NOT recursive. A task that locks a mutex it already
 * holds would otherwise park forever on itself, and a hang is the
 * worst possible diagnosis to be handed; sl_rt_error names it instead.
 * For the same reason unlock checks ownership: unlocking someone
 * else's mutex is always a bug, and it is one that otherwise shows up
 * much later as corruption in unrelated data.
 *
 * `owner` is compared, never dereferenced -- it is a task identity,
 * not a live reference, so it stays correct even if that task has
 * since exited (which is itself the bug of dropping a held lock). The
 * struct holds no counted pointers: its waiters are stack nodes owned
 * by the parked tasks. */
typedef struct {
    pthread_mutex_t mu;   /* guards the fields below, never user code */
    int held;
    sl_task *owner;       /* identity only; see the note above */
    sl_waiter *waiters, *waiters_tail;
} sl_mutex;

SL_API void sl_drop_mutex(void *p);
SL_API sl_mutex *sl_mutex_new(void);
SL_API void sl_mutex_lock(sl_mutex *m);
SL_API int sl_mutex_trylock(sl_mutex *m);
SL_API void sl_mutex_unlock(sl_mutex *m);

typedef struct {
    sl_chan *ch;         /* channel (kind 0/1); NULL for timeout/disabled */
    int kind;            /* 0 = recv, 1 = send, 2 = timeout (after/until) */
    int enabled;         /* 0 = disabled via `when false` or `until_never()` */
    long long deadline;  /* absolute mono-ns deadline when kind == 2 */
    void *val;           /* recv: output slot; send: value ptr; timeout: NULL */
    int closed;          /* recv result: channel closed & drained -> none */
} sl_sel_case;

SL_API int sl_select_run(sl_sel_case *cs, sl_waiter *nodes, int n,
    int has_default);

typedef struct { long long len; unsigned char *ptr; } sl_bytes;

SL_API sl_bytes *sl_bytes_alloc(long long n);
SL_API sl_bytes *sl_bytes_alloc_uninit(long long n);
SL_API sl_bytes *sl_bytes_new(const unsigned char *p, long long n);
SL_API_DECL sl_bytes sl_bytes_empty;
SL_API sl_bytes sl_bytes_static(const unsigned char *p, long long n);
SL_API int sl_bytes_at(sl_bytes *b, long long i, const char *at);
SL_API void sl_bytes_set(sl_bytes *b, long long i, unsigned char v);
SL_API sl_bytes *sl_bytes_concat(sl_bytes *a, sl_bytes *b);
SL_API sl_bytes *sl_bytes_slice(sl_bytes *b, long long s, long long e);
SL_API int sl_bytes_eq(sl_bytes *a, sl_bytes *b);
SL_API char *sl_str_from_n(const void *src, size_t n);
SL_API char *sl_str_seal(char *buf, size_t n);
SL_API char *sl_str_from_bytes(sl_bytes *b);
SL_API char *sl_str_from_wire(sl_wire w);
SL_API char *sl_str_from_peer(sl_peer p);
SL_API long long sl_wire_put_bytes(sl_wire w, long long off, sl_bytes *b);
SL_API sl_bytes *sl_bytes_from_str(const char *s);
SL_API sl_bytes *sl_to_le(unsigned long long v);
SL_API sl_bytes *sl_to_be(unsigned long long v);
SL_API unsigned long long sl_from_le(sl_bytes *b);
SL_API unsigned long long sl_from_be(sl_bytes *b);

/* buf_kind: SL_ARR_STACK_BUF for a list whose buffer is on its function's
 * stack (a literal escape analysis kept there: codegen builds the header),
 * 0 for a heap buffer. The first growth moves a stack buffer to the heap
 * (sl_arr_reserve); a drop frees only a heap one (sl_drop_arr). */
typedef struct {
    long long len, cap;
    unsigned char *data; /* elements stored inline */
    size_t esz;          /* element size in bytes */
    int elem_is_ptr;
    int buf_kind;        /* see above */
} sl_arr;

_Static_assert(sizeof(sl_arr) == 5 * sizeof(long long),
               "sl_arr: buf_kind must fit in the existing padding");
#define SL_ARR_STACK_BUF (-2)

SL_API void sl_drop_arr(void *p);
SL_API void sl_visit_arr(void *p, void (*cb)(void *, void *), void *ctx);
SL_API void sl_share_arr(void *p);
SL_API sl_arr *sl_arr_new(size_t esz, int elem_is_ptr);
SL_API void sl_arr_reserve(sl_arr *a, long long need);
SL_API_INLINE void *sl_arr_get(sl_arr *a, long long i, size_t esz,
    const char *at);
SL_API_INLINE void *sl_arr_at(sl_arr *a, long long i, size_t esz);
SL_API void sl_arr_push(sl_arr *a, void *val, size_t esz);
SL_API void *sl_arr_pop(sl_arr *a, size_t esz);
SL_API sl_arr *sl_arr_from(void *buf, long long n, size_t esz, int elem_is_ptr);
SL_API sl_arr *sl_arr_slice(sl_arr *a, long long s, long long e);
SL_API sl_arr *sl_arr_concat(sl_arr *a, sl_arr *b);

typedef struct {
    long long count, cap;
    size_t ksz, vsz;
    int kstr;            /* keys are NUL-terminated strings */
    int key_is_ptr, val_is_ptr;
    unsigned char *keys; /* cap slots */
    unsigned char *vals; /* cap slots */
    unsigned char *state;/* 0 = empty, else a hash tag (sl_map_tag) */
    /* Slot indices in insertion order, -1 where a key was deleted. A
     * delete leaves a gap instead of shifting the rest down, which cost
     * O(count) per delete (23 us on 100,000 keys); gaps are squeezed out
     * when the array fills (sl_map_compact) and on grow. 32-bit entries,
     * so order plus pos cost the bytes order alone used to. */
    int *order;          /* cap entries, [0, olen) in use */
    int *pos;            /* slot -> its index in order */
    long long olen;      /* order entries in use, gaps included */
} sl_map;

_Static_assert(sizeof(sl_map) == 12 * sizeof(long long),
               "sl_map: its layout is part of the ABI generated code sees");

SL_API void sl_drop_map(void *p);
SL_API void sl_visit_map(void *p, void (*cb)(void *, void *), void *ctx);
SL_API void sl_share_map(void *p);
SL_API sl_map *sl_map_new(size_t ksz, size_t vsz, int kstr, int key_is_ptr,
    int val_is_ptr);
SL_API void sl_map_put(sl_map *m, const void *k, const void *v);
SL_API void *sl_map_get(sl_map *m, const void *k);
SL_API int sl_map_has(sl_map *m, const void *k);
SL_API void sl_map_del(sl_map *m, const void *k);
SL_API char *sl_strdup(const char *s);
SL_API const char *sl_enum_name(int32_t ord, const char **names,
    const int32_t *values, int n);
SL_API int sl_enum_from_int(int32_t v, const int32_t *values, int n,
    int32_t *out_idx);
SL_API int sl_enum_from_str(const char *s, const char **names, int n,
    int32_t *out_idx);
SL_API int sl_str_parse_int(const char *s, long long *out, const char **err);
SL_API int sl_str_parse_f64(const char *s, double *out, const char **err);
SL_API char *sl_str_concat(const char *a, const char *b);
SL_API char *sl_str_join(const char *const *parts, int n);
SL_API char *sl_str_from_int(long long v);
SL_API char *sl_str_from_uint(unsigned long long v);
SL_API char *sl_str_from_float(double v);
SL_API char *sl_str_from_f32(float v);
SL_API void sl_print_f64(double v, int newline);
SL_API void sl_print_f32(float v, int newline);
SL_API char *sl_str_from_bool(bool v);
SL_API char *sl_str_from_fault(sl_fault f);
SL_API void sl_fault_print(sl_fault f, int newline);

typedef struct {
    int done;
    int panicked;
    int inline_only;
    char *err;
    unsigned char *val;
    size_t valsz;
    int val_is_ptr;
    sl_task *waiters; /* the tasks parked in join_wait, linked by `next` */
    pthread_mutex_t mu;
} sl_join;

SL_API void sl_drop_join(void *p);
SL_API void sl_share_join(void *p);
SL_API sl_join *sl_join_new(size_t valsz, int val_is_ptr);
SL_API sl_join *sl_join_new_inline(size_t valsz, int val_is_ptr);
SL_API void sl_join_finish(sl_join *j, const void *val);
SL_API int sl_join_wait(sl_join *j, void *out);
SL_API char *sl_join_err(sl_join *j);
SL_API __attribute__((noinline)) void sl_protect_run(void (*body)(void *),
    void *arg, sl_join *join);
SL_API __attribute__((noreturn)) void sl_rt_panic_tmp(const char *msg,
    const char *at);
SL_API void sl_uw_register_drops(void (*const *table)(void *), uint32_t count);

#endif
