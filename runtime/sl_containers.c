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

/* SL_DEV_DECL_BEGIN */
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
/* SL_DEV_DECL_END */

/* What a container does to one slot's contents under reference counting.
 * SL_ELEM_RC: the slot is one RC pointer (str, bytes, a gc struct, a list,
 * a map). SL_ELEM_VAL + i (sl_mem.h): the slot is an RC value -- an opt,
 * a result, a value struct holding RC pointers -- and the program's
 * element table knows how to reach the references inside it. Every other
 * kind holds no reference. Lists and maps of RC values used to be built
 * with kind 1, which nothing acted on: dropping an [opt[str]] leaked every
 * string in it, and sharing one left them on non-atomic counts. */
enum { SL_SLOT_DROP, SL_SLOT_SHARE, SL_SLOT_RETAIN };

static inline int sl_kind_is_rc(int kind) {
    return kind >= SL_ELEM_RC && kind <= SL_ELEM_RC_TRACED;
}

static inline int sl_slot_has_rc(int kind, size_t sz) {
    return (sl_kind_is_rc(kind) && sz == sizeof(void *)) || kind >= SL_ELEM_VAL;
}

/* The header flags a list or map is made with, from its slots' kind. One
 * that can be in a cycle is SL_HDR_CYCLIC, like a struct of a cyclic type,
 * so that releasing it registers it with the cycle collector. Only structs
 * were, and a cycle whose last outside reference was to a list in it (the
 * kids of a tree with parent links) leaked: letting go of the list told
 * nobody. SL_HDR_TRACED is for the collector of shared cycles, which also
 * follows channels and joins. */
static inline uint8_t sl_container_flags(int kind, size_t sz) {
    if (kind == SL_ELEM_RC_CYCLIC)
        return SL_HDR_CYCLIC | SL_HDR_TRACED;
    if (kind == SL_ELEM_RC_TRACED)
        return SL_HDR_TRACED;
    const sl_elem_ops *o = sl_rc_elem_ops_of(kind, sz);
    return o ? (uint8_t)o->hdr_flags : 0;
}

static void sl_slot_op(int kind, size_t sz, void *slot, int op) {
    if (sl_kind_is_rc(kind)) {
        if (sz != sizeof(void *))
            return;
        void *p;
        memcpy(&p, slot, sizeof p);
        if (!p)
            return;
        if (op == SL_SLOT_DROP)
            sl_release_str(p);
        else if (op == SL_SLOT_SHARE)
            sl_mark_shared_deep(p);
        else
            sl_retain_str(p);
        return;
    }
    const sl_elem_ops *o = sl_rc_elem_ops_of(kind, sz);
    if (!o)
        return;
    if (op == SL_SLOT_DROP)
        o->drop(slot);
    else if (op == SL_SLOT_SHARE)
        o->share(slot);
    else
        o->retain(slot);
}

/* Every RC block one slot holds, for the cycle collector (sl_orc.c). A
 * pointer slot may be a str literal, which has no header: only a real RC
 * block is handed on. */
static void sl_slot_visit(int kind, size_t sz, void *slot,
                          void (*cb)(void *, void *), void *ctx) {
    if (sl_kind_is_rc(kind)) {
        if (sz != sizeof(void *))
            return;
        void *p;
        memcpy(&p, slot, sizeof p);
        if (p && sl_str_is_rc(p))
            cb(p, ctx);
        return;
    }
    const sl_elem_ops *o = sl_rc_elem_ops_of(kind, sz);
    if (o && o->visit)
        o->visit(slot, cb, ctx);
}

/* The value in a slot of the traced container `owner` is about to move out
 * of it with no release (sl_rc_unmark). The slot still holds it. */
static void sl_unmark_child(void *child, void *ctx) {
    (void)ctx;
    sl_rc_unmark(child);
}

static inline void sl_slot_moves_out(void *owner, int kind, size_t sz,
                                     void *slot) {
    if (__builtin_expect(sl_rc_is_guarded(owner), 0))
        sl_slot_visit(kind, sz, slot, sl_unmark_child, NULL);
}

/* The op on slots [from, to) of a contiguous run. */
static void sl_slots_op(int kind, size_t sz, unsigned char *base,
                        long long from, long long to, int op) {
    if (!base || !sl_slot_has_rc(kind, sz))
        return;
    for (long long i = from; i < to; i++)
        sl_slot_op(kind, sz, base + (size_t)i * sz, op);
}

/* A channel, a mutex and a join exist to be reached from more than one
 * task, so each is born shared (atomic counts). They used to be raw
 * blocks that nothing released: make_chan leaked two blocks, make_mutex
 * one, every spawn's join one or two. */
SL_API void sl_drop_chan(void *p) {
    sl_chan *c = (sl_chan *)p;
    if (c->buf) {
        /* Values still queued: each holds the reference its send took. */
        for (int k = 0; k < c->count; k++) {
            int i = (c->head + k) % c->cap;
            sl_slot_op(c->elem_is_ptr, c->elemsz,
                       c->buf + (size_t)i * c->elemsz, SL_SLOT_DROP);
        }
        sl_rc_free_block(c->buf);
        c->buf = NULL;
    }
    pthread_mutex_destroy(&c->mu);
}

SL_API sl_chan *sl_chan_new(size_t elemsz, int cap, int elem_is_ptr) {
    if (cap < 1) cap = 1;
    sl_chan *c = (sl_chan *)sl_rc_alloc(
        sizeof(sl_chan), SL_TID_CHAN,
        (uint8_t)(SL_HDR_SHARED |
                  (sl_container_flags(elem_is_ptr, elemsz) & SL_HDR_TRACED)));
    c->buf = (unsigned char *)sl_alloc(elemsz * (size_t)cap);
    c->elemsz = elemsz;
    c->cap = cap;
    c->head = 0;
    c->count = 0;
    c->closed = 0;
    c->elem_is_ptr = elem_is_ptr;
    pthread_mutex_init(&c->mu, NULL);
    return c;
}

/* Moves the value at head into `out` and clears its slot, so the buffer
 * keeps nothing alive once it is received: the receiver takes over the
 * slot's references. Called with c->mu held. */
static void sl_chan_take(sl_chan *c, void *out) {
    unsigned char *slot = c->buf + (size_t)c->head * c->elemsz;
    sl_slot_moves_out(c, c->elem_is_ptr, c->elemsz, slot);
    sl_rc_unmark(c); /* the queue's other values are one place nearer */
    memcpy(out, slot, c->elemsz);
    memset(slot, 0, c->elemsz);
    c->head = (c->head + 1) % c->cap;
    c->count--;
}

/* Wait-list helpers, shared by chan, mutex and select. All three park
 * their blocked tasks the same way. */
/* A node is on its task's stack, so its task's stack is pinned while
 * another thread can reach it: from the push until the waker is done
 * with it (the end of sl_waiter_wake), or until its own task takes it
 * back off (sl_wl_remove). */
static void sl_wl_push(sl_waiter **head, sl_waiter **tail, sl_waiter *w) {
    atomic_fetch_add_explicit(&w->task->stack_pinned, 1, memory_order_acq_rel);
    w->next = NULL;
    if (*tail) (*tail)->next = w; else *head = w;
    *tail = w;
}
static sl_waiter *sl_wl_pop(sl_waiter **head, sl_waiter **tail) {
    sl_waiter *w = *head;
    if (w) { *head = w->next; if (!*head) *tail = NULL; w->next = NULL; }
    return w;
}
/* Only select needs this: a plain waiter is always removed by whoever
 * wakes it, but a select that fires on ONE channel has to take its
 * nodes off the other N-1. A missing node is not an error -- a waker
 * may already have popped it (see sl_waiter_wake returning 0). */
static void sl_wl_remove(sl_waiter **head, sl_waiter **tail,
                         sl_waiter *w) {
    sl_waiter **pp = head;
    sl_waiter *prev = NULL;
    while (*pp) {
        if (*pp == w) {
            *pp = w->next;
            if (*tail == w) *tail = prev;
            w->next = NULL;
            atomic_fetch_sub_explicit(&w->task->stack_pinned, 1,
                                      memory_order_acq_rel);
            return;
        }
        prev = *pp;
        pp = &(*pp)->next;
    }
}

/* The select bookkeeping a waiter points at. Lives on the selecting
 * task's own stack, like the nodes themselves. */
/* SL_DEV_DECL_BEGIN */
typedef struct sl_select {
    pthread_mutex_t mu;
    int woken;  /* some channel has claimed this select; at most one may */
    int parked; /* the task has actually switched out, so resuming it is
                   legal -- see sl_select_run for why this is separate */
    sl_task *task;
} sl_select;
/* SL_DEV_DECL_END */

/* Wake one waiter, under the owning channel's lock.
 *
 * Returns 1 if the task was resumed (or is guaranteed to be), 0 if this
 * node belonged to a select that another channel already claimed -- in
 * which case the caller should move on to the next waiter, because this
 * one is not going to consume anything.
 *
 * Lock order is channel-then-select, always. sl_select_run never holds
 * sel->mu while taking a channel lock, so there is no cycle.
 *
 * `woken` and `parked` are separate on purpose. Setting `woken` claims
 * the select, but the selecting task may not have switched out yet: it
 * enqueues on every channel BEFORE it parks, so a waker can find the
 * node while the task is still running. Resuming a task that is not
 * parked is precisely the corruption sl_worker_after_switch's comments
 * describe. So a waker that claims an unparked select resumes nothing
 * and returns 1 anyway -- the claim is enough, because the selecting
 * task checks `woken` under this same lock before deciding to park, and
 * will skip the park and re-poll instead. */
static int sl_waiter_wake_node(sl_waiter *w) {
    struct sl_select *s = w->sel;
    if (!s) {
        sl_task_resume(w->task);
        return 1;
    }
    pthread_mutex_lock(&s->mu);
    if (s->woken) {
        pthread_mutex_unlock(&s->mu);
        return 0;
    }
    s->woken = 1;
    if (!s->parked) {
        pthread_mutex_unlock(&s->mu);
        return 1; /* claimed; it has not parked yet and now never will */
    }
    pthread_mutex_unlock(&s->mu);
    sl_task_resume(s->task);
    return 1;
}

/* The node, and a select's bookkeeping, are read before the pin is let
   go: once it is, the task's stack may move. */
static int sl_waiter_wake(sl_waiter *w) {
    sl_task *owner = w->task;
    int r = sl_waiter_wake_node(w);
    atomic_fetch_sub_explicit(&owner->stack_pinned, 1, memory_order_acq_rel);
    return r;
}

/* Hand the value to the first waiter that can actually take it. A
 * claimed-elsewhere select is skipped rather than counted. */
static void sl_wl_wake_one(sl_waiter **head, sl_waiter **tail) {
    sl_waiter *w;
    while ((w = sl_wl_pop(head, tail)))
        if (sl_waiter_wake(w))
            return;
}

/* chan_send/chan_recv now PARK a blocked task
 * (sl_task_park/sl_task_resume, sl_pool.c) instead of blocking
 * the OS thread on a condvar -- the worker that was running the
 * blocked task goes back to servicing the run queue instead of
 * sitting idle. A woken waiter re-locks c->mu and re-checks the loop
 * condition itself, exactly like the old condvar-signal-then-
 * recheck did -- it is never handed a value directly, just told a
 * value (or a close) MIGHT now be available. The two bugs a review
 * found in this design before it was built: a lost-wakeup race (closed
 * by sl_task_park releasing c->mu only after the switch), and main()'s
 * own top-level task having no dispatch loop to resume into (main runs
 * as a task like any other). */
SL_API void sl_chan_send(sl_chan *c, const void *val) {
    /* Bracketed entry-to-every-return -- NOT
     * just around sl_task_park's own internal body (already covered
     * there). The bracket covers the whole park transition, which is
     * a live async-preemption target in its own right; see
     * sl_task_park's own comment (sl_pool.c). The wait-list half
     * of the original hazard is gone now that the link lives in a
     * stack node rather than in sl_task.next -- see the wait-list
     * commentary at the top of this file. */
    sl_waiter self;
    self.sel = NULL;
    sl_rt_preempt_disable();
    pthread_mutex_lock(&c->mu);
    while (c->count == c->cap && !c->closed) {
        /* sl_rt_cur(), NOT a raw sl_rt_current_task read. The bracket
         * this function opened makes a raw read safe against ASYNC
         * preemption, which is what that exemption was written for --
         * but it says nothing about the migration sl_task_park performs
         * ITSELF. park is a context switch: the task resumes on
         * whichever worker dequeues it, so on the second and later trips
         * round this loop a compiler that cached the thread-affine
         * address of sl_rt_current_task before the park reads the OLD
         * worker's slot -- which by then names whatever task that worker
         * is now running. Confirmed at -O2, not theorised: comparing the
         * raw read against a value captured before the park trips
         * immediately. */
        self.task = sl_rt_cur();
        sl_task_set_wait(self.task, "chan send");
        sl_wl_push(&c->send_waiters, &c->send_waiters_tail, &self);
        sl_task_park(&c->mu); /* leaves c->mu locked across the switch --
            see sl_task_park's own comment (sl_pool.c) for why */
        pthread_mutex_lock(&c->mu); /* re-acquire before re-checking */
    }
    if (c->closed) {
        pthread_mutex_unlock(&c->mu);
        sl_rt_preempt_enable();
        sl_rt_error("send on closed channel", 0, 0);
        return;
    }
    int tail = (c->head + c->count) % c->cap;
    memcpy(c->buf + (size_t)tail * c->elemsz, val, c->elemsz);
    c->count++;
    sl_wl_wake_one(&c->recv_waiters, &c->recv_waiters_tail);
    pthread_mutex_unlock(&c->mu);
    sl_rt_preempt_enable();
}

/* returns 1 with *out populated, or 0 if closed and drained empty */
SL_API int sl_chan_recv(sl_chan *c, void *out) {
    /* Same bracket, same reason, as
     * sl_chan_send's own comment above -- entry-to-every-return, not
     * just sl_task_park's own internal coverage. This is the far more
     * heavily-exercised half of the pair for a producer/consumer
     * workload like concurrent_compute's own results-collection loop
     * (one long-lived task calling chan_recv in a loop, parking and
     * resuming across many different, real pool-worker OS threads over
     * its lifetime -- each resume makes it a live async-preemption
     * target again, regardless of which thread first ran it) --
     * root-caused directly to a real crash (a SEGV on a tiny, garbage
     * address, from the run queue's own ->next chain having been
     * corrupted by exactly this unbracketed window) before this fix. */
    sl_waiter self;
    self.sel = NULL;
    sl_rt_preempt_disable();
    pthread_mutex_lock(&c->mu);
    while (c->count == 0 && !c->closed) {
        /* sl_rt_cur(), not a raw read -- see sl_chan_send's own copy of
         * this loop for the full reasoning. Same hazard, same fix. */
        self.task = sl_rt_cur();
        sl_task_set_wait(self.task, "chan recv");
        sl_wl_push(&c->recv_waiters, &c->recv_waiters_tail, &self);
        sl_task_park(&c->mu);
        pthread_mutex_lock(&c->mu);
    }
    if (c->count == 0) {
        pthread_mutex_unlock(&c->mu);
        sl_rt_preempt_enable();
        return 0;
    }
    sl_chan_take(c, out);
    sl_wl_wake_one(&c->send_waiters, &c->send_waiters_tail);
    pthread_mutex_unlock(&c->mu);
    sl_rt_preempt_enable();
    return 1;
}

/* Wakes everyone it can. A select already claimed by another channel is
 * skipped (sl_waiter_wake returns 0) rather than retried -- it is about
 * to re-poll every one of its cases anyway, and will see the close
 * then. */
SL_API void sl_chan_close(sl_chan *c) {
    pthread_mutex_lock(&c->mu);
    c->closed = 1;
    sl_waiter *w;
    while ((w = sl_wl_pop(&c->recv_waiters, &c->recv_waiters_tail)))
        sl_waiter_wake(w);
    while ((w = sl_wl_pop(&c->send_waiters, &c->send_waiters_tail)))
        sl_waiter_wake(w);
    pthread_mutex_unlock(&c->mu);
}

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

/* SL_DEV_DECL_BEGIN */
typedef struct {
    pthread_mutex_t mu;   /* guards the fields below, never user code */
    int held;
    sl_task *owner;       /* identity only; see the note above */
    sl_waiter *waiters, *waiters_tail;
} sl_mutex;
/* SL_DEV_DECL_END */

SL_API void sl_drop_mutex(void *p) {
    pthread_mutex_destroy(&((sl_mutex *)p)->mu);
}

SL_API sl_mutex *sl_mutex_new(void) {
    sl_mutex *m = (sl_mutex *)sl_rc_alloc(sizeof(sl_mutex), SL_TID_MUTEX,
                                          SL_HDR_SHARED);
    m->held = 0;
    m->owner = NULL;
    m->waiters = NULL;
    m->waiters_tail = NULL;
    pthread_mutex_init(&m->mu, NULL);
    return m;
}

/* Bracketed entry-to-every-return, exactly like sl_chan_send/recv: the
 * window between sl_wl_push writing this task's ->next and
 * sl_task_park actually suspending is a live async-preemption target,
 * and a preemption landing there would overwrite that same ->next with
 * a run-queue link. See sl_chan_send's own comment for the full
 * reasoning -- same hazard, same fix, same sl_rt_cur() rule across the
 * park (the task may resume on a different worker). */
SL_API void sl_mutex_lock(sl_mutex *m) {
    sl_waiter self;
    self.sel = NULL;
    sl_rt_preempt_disable();
    pthread_mutex_lock(&m->mu);
    if (m->held && m->owner == sl_rt_cur()) {
        pthread_mutex_unlock(&m->mu);
        sl_rt_preempt_enable();
        sl_rt_error("mutex_lock: this task already holds this mutex "
                    "(slang mutexes are not recursive)", 0, 0);
        return;
    }
    while (m->held) {
        self.task = sl_rt_cur();
        sl_task_set_wait(self.task, "mutex");
        sl_wl_push(&m->waiters, &m->waiters_tail, &self);
        sl_task_park(&m->mu); /* leaves m->mu locked across the switch */
        pthread_mutex_lock(&m->mu);
    }
    m->held = 1;
    m->owner = sl_rt_cur();
    pthread_mutex_unlock(&m->mu);
    sl_rt_preempt_enable();
}

/* returns 1 if the lock was taken, 0 if it is held by someone else */
SL_API int sl_mutex_trylock(sl_mutex *m) {
    int got = 0;
    sl_rt_preempt_disable();
    pthread_mutex_lock(&m->mu);
    if (!m->held) {
        m->held = 1;
        m->owner = sl_rt_cur();
        got = 1;
    }
    pthread_mutex_unlock(&m->mu);
    sl_rt_preempt_enable();
    return got;
}

SL_API void sl_mutex_unlock(sl_mutex *m) {
    sl_rt_preempt_disable();
    pthread_mutex_lock(&m->mu);
    if (!m->held) {
        pthread_mutex_unlock(&m->mu);
        sl_rt_preempt_enable();
        sl_rt_error("mutex_unlock: this mutex is not locked", 0, 0);
        return;
    }
    if (m->owner != sl_rt_cur()) {
        pthread_mutex_unlock(&m->mu);
        sl_rt_preempt_enable();
        sl_rt_error("mutex_unlock: this task does not hold this mutex",
                    0, 0);
        return;
    }
    m->held = 0;
    m->owner = NULL;
    /* Resumed while m->mu is still held -- the same rule sl_task_resume
     * documents: the waker holds the lock protecting the wait list the
     * task was just removed from, so t->next is free to reuse. The
     * woken task re-checks m->held itself; it is not handed the lock,
     * so a trylock racing in between is a legal outcome, not a bug. */
    sl_waiter *w = sl_wl_pop(&m->waiters, &m->waiters_tail);
    if (w)
        sl_waiter_wake(w);
    pthread_mutex_unlock(&m->mu);
    sl_rt_preempt_enable();
}

/* ---- select: wait on several channels (and/or timeout) at once --------
 *
 * One sl_sel_case per arm, built by the caller (generated C) alongside
 * an sl_waiter array of the same length. Both live on the selecting
 * task's stack, and so does the sl_select they share -- nothing here
 * allocates.
 *
 * The shape is poll-then-park-then-repoll rather than a rendezvous
 * handoff. That is affordable because slang channels are ALWAYS
 * buffered (sl_chan_new clamps cap to >= 1), so a value is never handed
 * from one task directly into another's frame: it always goes through
 * the buffer, and a woken select can simply look again. Losing the race
 * to another receiver just means going round once more, which is
 * correct, if occasionally wasteful, and removes the whole class of
 * handoff bugs.
 *
 * Polling starts at a rotating offset. Without it, case 0 would win
 * every time both are ready, and a busy first channel would starve
 * every later arm indefinitely. The counter is deliberately relaxed:
 * it only has to vary, never to be exact. */

/* SL_DEV_DECL_BEGIN */
typedef struct {
    sl_chan *ch;         /* channel (kind 0/1); NULL for timeout/disabled */
    int kind;            /* 0 = recv, 1 = send, 2 = timeout (after/until) */
    int enabled;         /* 0 = disabled via `when false` or `until_never()` */
    long long deadline;  /* absolute mono-ns deadline when kind == 2 */
    void *val;           /* recv: output slot; send: value ptr; timeout: NULL */
    int closed;          /* recv result: channel closed & drained -> none */
} sl_sel_case;
/* SL_DEV_DECL_END */

typedef struct sl_sel_timer {
    struct sl_sel_timer *next;
    struct sl_select *sel;
    long long deadline_ns;
    int linked;
} sl_sel_timer;

static sl_sel_timer *sl_sel_timers = NULL;
static pthread_mutex_t sl_sel_timer_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t sl_sel_timer_cond = PTHREAD_COND_INITIALIZER;
static pthread_once_t sl_sel_timer_once = PTHREAD_ONCE_INIT;

#define SL_SEL_TIMER_MAX_WAIT_NS 1000000000LL

/* Background timer thread for `select` timeout arms (starts lazily on the
 * first timed select that actually needs to park). Follows sl_time_thread's
 * monotonic-delta re-derivation (portable across macOS without
 * pthread_condattr_setclock) and acquires locks strictly in
 * sl_sel_timer_mu -> sel->mu order (never held concurrently with ch->mu;
 * sl_select_run never holds sel->mu when locking sl_sel_timer_mu). Holding
 * sl_sel_timer_mu through sel->mu unlock / sl_task_resume guarantees
 * sl_sel_timer_remove() cannot return into an unwinding frame while this
 * thread still touches `sel`. */
static void *sl_sel_timer_thread(void *arg) {
    (void)arg;
    pthread_mutex_lock(&sl_sel_timer_mu);
    for (;;) {
        long long now_ns = sl_now_ns();
        while (sl_sel_timers && sl_sel_timers->deadline_ns <= now_ns) {
            sl_sel_timer *tm = sl_sel_timers;
            sl_sel_timers = tm->next;
            tm->next = NULL;
            tm->linked = 0;
            sl_select *sel = tm->sel;
            pthread_mutex_lock(&sel->mu);
            if (!sel->woken) {
                sel->woken = 1;
                if (sel->parked) {
                    sl_task *t = sel->task;
                    pthread_mutex_unlock(&sel->mu);
                    sl_task_resume(t);
                    continue;
                }
            }
            pthread_mutex_unlock(&sel->mu);
        }
        long long wait_ns = sl_sel_timers
            ? sl_sel_timers->deadline_ns - now_ns : -1;
        if (wait_ns < 0) {
            pthread_cond_wait(&sl_sel_timer_cond, &sl_sel_timer_mu);
            continue;
        }
        if (wait_ns > SL_SEL_TIMER_MAX_WAIT_NS)
            wait_ns = SL_SEL_TIMER_MAX_WAIT_NS;
        struct timespec rt;
        clock_gettime(CLOCK_REALTIME, &rt);
        long long target_ns = (long long)rt.tv_sec * 1000000000LL +
                              rt.tv_nsec + wait_ns;
        struct timespec abstime;
        abstime.tv_sec = (time_t)(target_ns / 1000000000LL);
        abstime.tv_nsec = (long)(target_ns % 1000000000LL);
        pthread_cond_timedwait(&sl_sel_timer_cond, &sl_sel_timer_mu, &abstime);
    }
    return NULL;
}

static void sl_sel_timer_init(void) {
    pthread_t th;
    if (sl_rt_thread_spawn(&th, sl_sel_timer_thread, NULL) != 0) {
        fprintf(stderr, "slang: failed to start select timer thread\n");
        exit(1);
    }
    pthread_detach(th);
}

static void sl_sel_timer_add(sl_sel_timer *tm) {
    pthread_once(&sl_sel_timer_once, sl_sel_timer_init);
    pthread_mutex_lock(&sl_sel_timer_mu);
    sl_sel_timer **pp = &sl_sel_timers;
    while (*pp && (*pp)->deadline_ns <= tm->deadline_ns)
        pp = &(*pp)->next;
    int is_head = (pp == &sl_sel_timers);
    tm->next = *pp;
    *pp = tm;
    tm->linked = 1;
    if (is_head)
        pthread_cond_signal(&sl_sel_timer_cond);
    pthread_mutex_unlock(&sl_sel_timer_mu);
}

static void sl_sel_timer_remove(sl_sel_timer *tm) {
    pthread_mutex_lock(&sl_sel_timer_mu);
    if (tm->linked) {
        sl_sel_timer **pp = &sl_sel_timers;
        while (*pp && *pp != tm)
            pp = &(*pp)->next;
        if (*pp)
            *pp = tm->next;
        tm->next = NULL;
        tm->linked = 0;
    }
    pthread_mutex_unlock(&sl_sel_timer_mu);
}

static _Atomic unsigned sl_sel_rr = 0;

/* 1 = this arm fired, 0 = not ready, -1 = send on a closed channel
 * (the caller reports it after unlocking; panicking with a lock held
 * is what sl_rt_error_at's own comment forbids). Called with ch->mu
 * held. */
static int sl_sel_try_locked(sl_sel_case *sc) {
    sl_chan *c = sc->ch;
    if (sc->kind == 1) {
        if (c->closed)
            return -1;
        if (c->count == c->cap)
            return 0;
        int tail = (c->head + c->count) % c->cap;
        memcpy(c->buf + (size_t)tail * c->elemsz, sc->val, c->elemsz);
        c->count++;
        /* As sl_chan_send does: wake one receiver. The caller,
         * sl_select_run, holds the preempt bracket. */
sl_wl_wake_one(&c->recv_waiters, &c->recv_waiters_tail);
        return 1;
    }
    if (c->count > 0) {
        sl_chan_take(c, sc->val);
        sc->closed = 0;
        sl_wl_wake_one(&c->send_waiters, &c->send_waiters_tail);
        return 1;
    }
    if (c->closed) {
        sc->closed = 1; /* fires immediately, forever, with none */
        return 1;
    }
    return 0;
}

/* One pass over every enabled channel arm, starting at a rotating offset.
 * Returns the index that fired, or -1 for none; sets *bad on a send to a
 * closed channel. */
static int sl_sel_poll(sl_sel_case *cs, int n, int *bad) {
    unsigned start = atomic_fetch_add(&sl_sel_rr, 1u);
    int k;
    for (k = 0; k < n; k++) {
        int r;
        int i = (int)((start + (unsigned)k) % (unsigned)n);
        if (!cs[i].enabled || cs[i].kind == 2)
            continue;
        pthread_mutex_lock(&cs[i].ch->mu);
        r = sl_sel_try_locked(&cs[i]);
        pthread_mutex_unlock(&cs[i].ch->mu);
        if (r < 0) {
            *bad = 1;
            return -1;
        }
        if (r > 0)
            return i;
    }
    return -1;
}

static void sl_sel_enqueue(sl_sel_case *cs, sl_waiter *nodes, int n,
                           struct sl_select *sel, sl_task *t) {
    int i;
    for (i = 0; i < n; i++) {
        if (!cs[i].enabled || cs[i].kind == 2)
            continue;
        nodes[i].task = t;
        nodes[i].sel = sel;
        pthread_mutex_lock(&cs[i].ch->mu);
        if (cs[i].kind == 1)
            sl_wl_push(&cs[i].ch->send_waiters,
                       &cs[i].ch->send_waiters_tail, &nodes[i]);
        else
            sl_wl_push(&cs[i].ch->recv_waiters,
                       &cs[i].ch->recv_waiters_tail, &nodes[i]);
        pthread_mutex_unlock(&cs[i].ch->mu);
    }
}

/* Off every list before `sel` and `nodes` (both stack objects in
 * sl_select_run's frame) can go out of scope. Taking each channel lock
 * here is also what serialises against a waker part-way through
 * sl_waiter_wake on one of these nodes. A node a waker already popped
 * is simply not found, which sl_wl_remove treats as success. */
static void sl_sel_dequeue(sl_sel_case *cs, sl_waiter *nodes, int n) {
    int i;
    for (i = 0; i < n; i++) {
        if (!cs[i].enabled || cs[i].kind == 2)
            continue;
        pthread_mutex_lock(&cs[i].ch->mu);
        if (cs[i].kind == 1)
            sl_wl_remove(&cs[i].ch->send_waiters,
                         &cs[i].ch->send_waiters_tail, &nodes[i]);
        else
            sl_wl_remove(&cs[i].ch->recv_waiters,
                         &cs[i].ch->recv_waiters_tail, &nodes[i]);
        pthread_mutex_unlock(&cs[i].ch->mu);
    }
}

/* Returns the index of the arm that fired, or -1 for the default arm.
 * With no default and no arm ever becoming ready, this parks forever --
 * except if all arms are disabled (`when false` / `until_never`) and there
 * is no default, which fails immediately instead of deadlocking forever. */
SL_API int sl_select_run(sl_sel_case *cs, sl_waiter *nodes, int n,
                         int has_default) {
    int t_idx = -1, n_chan_enabled = 0;
    long long t_deadline = 0;
    for (int i = 0; i < n; i++) {
        if (!cs[i].enabled)
            continue;
        if (cs[i].kind == 2) {
            if (t_idx < 0 || cs[i].deadline < t_deadline) {
                t_idx = i;
                t_deadline = cs[i].deadline;
            }
        } else {
            n_chan_enabled++;
        }
    }
    if (n_chan_enabled == 0 && t_idx < 0) {
        if (has_default)
            return -1;
        sl_rt_error("select: all arms disabled with no default", 0, 0);
    }

    sl_select sel;
    sl_sel_timer tm;
    int fired, bad_send = 0;

    pthread_mutex_init(&sel.mu, NULL);
    sel.woken = 0;
    sel.parked = 0;
    sel.task = NULL;
    tm.next = NULL;
    tm.sel = &sel;
    tm.deadline_ns = t_deadline;
    tm.linked = 0;

    /* Bracketed entry-to-every-return, the same rule chan and mutex
     * follow: this function parks, and the park transition is a live
     * async-preemption target. */
    sl_rt_preempt_disable();
    for (;;) {
        fired = sl_sel_poll(cs, n, &bad_send);
        if (bad_send || fired >= 0)
            break;
        if (t_idx >= 0 && sl_now_ns() >= t_deadline) {
            fired = t_idx;
            break;
        }
        if (has_default) {
            fired = -1;
            break;
        }

        sel.task = sl_rt_cur();
        sl_sel_enqueue(cs, nodes, n, &sel, sel.task);
        if (t_idx >= 0)
            sl_sel_timer_add(&tm);

        fired = sl_sel_poll(cs, n, &bad_send);
        if (bad_send || fired >= 0) {
            /* Never parked, so no waker can be holding a resume for us;
             * sl_waiter_wake only resumes when `parked` is set. */
            sl_sel_dequeue(cs, nodes, n);
            if (t_idx >= 0)
                sl_sel_timer_remove(&tm);
            break;
        }
        if (t_idx >= 0 && sl_now_ns() >= t_deadline) {
            fired = t_idx;
            sl_sel_dequeue(cs, nodes, n);
            sl_sel_timer_remove(&tm);
            break;
        }

        pthread_mutex_lock(&sel.mu);
        if (sel.woken) {
            /* Claimed while we were enqueueing or polling. Do NOT park:
             * that waker resumed nothing, because it saw parked == 0.
             * The claim was the whole message. */
            pthread_mutex_unlock(&sel.mu);
        } else {
            sel.parked = 1; /* set under sel.mu, which is not released
                until the context switch has completed -- so a waker
                that observes this is looking at a task that really has
                switched out */
            sl_task_set_wait(sl_rt_cur(), "select");
            sl_task_park(&sel.mu);
        }

        sl_sel_dequeue(cs, nodes, n);
        if (t_idx >= 0)
            sl_sel_timer_remove(&tm);
        /* Safe to reset unlocked: every node/timer is unlinked above, so no
         * waker can still reach &sel. */
        sel.woken = 0;
        sel.parked = 0;
    }

    pthread_mutex_destroy(&sel.mu);
    sl_rt_preempt_enable();
    if (bad_send)
        sl_rt_error("send on closed channel", 0, 0);
    return fired;
}

/* ---- bytes: length-prefixed, binary-safe sequences ---- */

/* SL_DEV_DECL_BEGIN */
typedef struct { long long len; unsigned char *ptr; } sl_bytes;
/* SL_DEV_DECL_END */

/* A bytes and its data in one allocation, ptr pointing just past the
 * header: one object instead of two (runtime/VALUE_REPRESENTATION.md).
 * Every runtime constructor goes through here, and one release frees
 * both. */
_Static_assert(sizeof(sl_bytes) == 2 * sizeof(void *) &&
               offsetof(sl_bytes, ptr) == sizeof(void *),
               "bytes: ptr at a fixed offset");
SL_API sl_bytes *sl_bytes_alloc(long long n) {
    sl_bytes *b = (sl_bytes *)sl_rc_alloc(sizeof(sl_bytes) + (size_t)(n > 0 ? n : 1),
                                          SL_TID_BYTES, 0);
    b->len = n;
    b->ptr = (unsigned char *)(b + 1);
    return b;
}

/* sl_bytes_alloc for data the caller fills in full at once: the data is
 * not cleared (sl_alloc_uninit), only the header is set. */
SL_API sl_bytes *sl_bytes_alloc_uninit(long long n) {
    sl_bytes *b = (sl_bytes *)sl_rc_alloc_uninit(
        sizeof(sl_bytes) + (size_t)(n > 0 ? n : 1), SL_TID_BYTES, 0);
    b->len = n;
    b->ptr = (unsigned char *)(b + 1);
    return b;
}

SL_API sl_bytes *sl_bytes_new(const unsigned char *p, long long n) {
    sl_bytes *b = sl_bytes_alloc_uninit(n);
    if (n > 0) memcpy(b->ptr, p, (size_t)n);
    return b;
}

/* What every `b""` literal evaluates to (codegen, EX_BYTES), instead of
 * two fresh allocations per evaluation. Sharing one object is sound only
 * because no operation changes a bytes' length or pointer after it is
 * built: the one in-place write, `b[i] = v`, is bounds-checked and so
 * can never land in a zero-length value. Static, so never counted:
 * retain and release recognise it as not heap-owned (the page registry,
 * sl_rc.c), as they do string literals. */
static unsigned char sl_bytes_empty_data[1];
SL_API sl_bytes sl_bytes_empty = { 0, sl_bytes_empty_data };

SL_API sl_bytes sl_bytes_static(const unsigned char *p, long long n) {
    sl_bytes b;
    b.len = n;
    b.ptr = (unsigned char *)p;
    return b;
}

SL_API int sl_bytes_at(sl_bytes *b, long long i, const char *at) {
    if (i < 0 || i >= b->len)
        sl_rt_error_at("byte index out of bounds", i, b->len, at);
    return (int)b->ptr[i];
}

SL_API void sl_bytes_set(sl_bytes *b, long long i, unsigned char v) {
    if (i < 0 || i >= b->len)
        sl_rt_error("byte index out of bounds", i, b->len);
    b->ptr[i] = v;
}

SL_API sl_bytes *sl_bytes_concat(sl_bytes *a, sl_bytes *b) {
    sl_bytes *r = sl_bytes_alloc(a->len + b->len);
    if (a->len) memcpy(r->ptr, a->ptr, (size_t)a->len);
    if (b->len) memcpy(r->ptr + a->len, b->ptr, (size_t)b->len);
    return r;
}

SL_API sl_bytes *sl_bytes_slice(sl_bytes *b, long long s, long long e) {
    if (s < 0) s = 0;
    if (e > b->len) e = b->len;
    if (e < s) e = s;
    sl_bytes *r = sl_bytes_alloc(e - s);
    if (r->len) memcpy(r->ptr, b->ptr + s, (size_t)r->len);
    return r;
}

SL_API int sl_bytes_eq(sl_bytes *a, sl_bytes *b) {
    if (a->len != b->len) return 0;
    return a->len == 0 || memcmp(a->ptr, b->ptr, (size_t)a->len) == 0;
}

/* ---- bytes -> str: a str never holds a zero byte ----
 *
 * A str is a NUL-terminated C string, so a zero byte copied into one
 * silently ended it there: to_str(b"admin\0.evil") compared equal to
 * "admin", and a JSON key "id\u0000zz" filled the field "id". Wherever
 * outside bytes become a str, each zero byte is written as U+FFFD (EF BF
 * BD) instead -- nothing is cut short, the result differs visibly from
 * any string without it, and no input can make the conversion fail.
 * memchr finds no zero in the common case at about the cost of the copy
 * itself. */
static size_t sl_nul_fffd_len(const unsigned char *p, size_t n) {
    size_t out = n;
    const unsigned char *z = n ? (const unsigned char *)memchr(p, 0, n) : NULL;
    while (z) {
        out += 2;
        size_t rest = n - (size_t)(z + 1 - p);
        z = rest ? (const unsigned char *)memchr(z + 1, 0, rest) : NULL;
    }
    return out;
}

/* Copies n bytes to dst, each zero as EF BF BD; dst holds
 * sl_nul_fffd_len(p, n) bytes. Returns the bytes written. */
static size_t sl_nul_fffd_copy(unsigned char *dst, const unsigned char *p,
                               size_t n) {
    size_t w = 0;
    for (size_t i = 0; i < n; i++) {
        if (p[i]) {
            dst[w++] = p[i];
        } else {
            dst[w++] = 0xEF;
            dst[w++] = 0xBF;
            dst[w++] = 0xBD;
        }
    }
    return w;
}

/* A new str from n outside bytes. */
SL_API char *sl_str_from_n(const void *src, size_t n) {
    const unsigned char *p = (const unsigned char *)src;
    if (!n || !memchr(p, 0, n)) {
        char *out = (char *)sl_alloc_uninit(n + 1);
        if (n) memcpy(out, p, n);
        out[n] = 0;
        return out;
    }
    size_t m = sl_nul_fffd_len(p, n);
    char *out = (char *)sl_alloc_uninit(m + 1);
    sl_nul_fffd_copy((unsigned char *)out, p, n);
    out[m] = 0;
    return out;
}

/* buf (sl_alloc'd, n + 1 bytes) filled by a decoder: terminated in place when it
 * holds no zero byte, else copied with each one replaced. */
SL_API char *sl_str_seal(char *buf, size_t n) {
    if (!n || !memchr(buf, 0, n)) {
        buf[n] = 0;
        return buf;
    }
    return sl_str_from_n(buf, n);
}

SL_API char *sl_str_from_bytes(sl_bytes *b) {
    return sl_str_from_n(b->ptr, (size_t)b->len);
}

/* The wire counterpart. A wire is a view into arena memory, so
 * this is the one allocation -- there is no header to also allocate the
 * way sl_bytes has one, which is what makes to_str(w[a..b]) one
 * allocation where to_str(to_bytes(w[a..b])) was three. */
SL_API char *sl_str_from_wire(sl_wire w) {
    return sl_str_from_n(w.ptr, (size_t)w.len);
}

/* to_str(peer): "1.2.3.4:5678", as println and inspect render a peer.
 * snprintf inside a preempt bracket (it can take libc's locale lock); the
 * one allocation after it. */
SL_API char *sl_str_from_peer(sl_peer p) {
    char buf[32];
    sl_rt_preempt_disable();
    int n = snprintf(buf, sizeof(buf), "%u.%u.%u.%u:%u",
                     (unsigned)((p.addr >> 24) & 255u),
                     (unsigned)((p.addr >> 16) & 255u),
                     (unsigned)((p.addr >> 8) & 255u),
                     (unsigned)(p.addr & 255u), (unsigned)p.port);
    sl_rt_preempt_enable();
    if (n < 0)
        n = 0;
    if (n >= (int)sizeof(buf))
        n = (int)sizeof(buf) - 1;
    char *out = (char *)sl_alloc((size_t)n + 1);
    memcpy(out, buf, (size_t)n);
    out[n] = 0;
    return out;
}

/* wire_put_bytes: the sl_bytes counterpart of sl_wire_put (sl_core.c) --
 * split across the two files because sl_bytes isn't defined yet where
 * sl_wire is. Same contract: writes only what fits, returns the count. */
SL_API long long sl_wire_put_bytes(sl_wire w, long long off, sl_bytes *b) {
    long long room, n;
    if (!b || off < 0 || off > w.len)
        return 0;
    room = w.len - off;
    n = b->len;
    if (n > room)
        n = room;
    if (n > 0)
        memcpy(w.ptr + off, b->ptr, (size_t)n);
    return n;
}

SL_API sl_bytes *sl_bytes_from_str(const char *s) {
    return sl_bytes_new((const unsigned char *)s, (long long)strlen(s));
}

SL_API sl_bytes *sl_to_le(unsigned long long v) {
    unsigned char buf[8];
    for (int i = 0; i < 8; i++)
        buf[i] = (unsigned char)((v >> (8 * i)) & 0xff);
    return sl_bytes_new(buf, 8);
}

SL_API sl_bytes *sl_to_be(unsigned long long v) {
    unsigned char buf[8];
    for (int i = 0; i < 8; i++)
        buf[7 - i] = (unsigned char)((v >> (8 * i)) & 0xff);
    return sl_bytes_new(buf, 8);
}

SL_API unsigned long long sl_from_le(sl_bytes *b) {
    if (b->len != 8)
        sl_rt_error("from_le expects exactly 8 bytes", b->len, 8);
    unsigned long long v = 0;
    for (int i = 7; i >= 0; i--) v = (v << 8) | b->ptr[i];
    return v;
}

SL_API unsigned long long sl_from_be(sl_bytes *b) {
    if (b->len != 8)
        sl_rt_error("from_be expects exactly 8 bytes", b->len, 8);
    unsigned long long v = 0;
    for (int i = 0; i < 8; i++) v = (v << 8) | b->ptr[i];
    return v;
}

/* ---- growable arrays ---- */

/* buf_kind: SL_ARR_STACK_BUF for a list whose buffer is on its function's
 * stack (a literal escape analysis kept there: codegen builds the header),
 * 0 for a heap buffer. The first growth moves a stack buffer to the heap
 * (sl_arr_reserve); a drop frees only a heap one (sl_drop_arr). */
/* SL_DEV_DECL_BEGIN */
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
/* SL_DEV_DECL_END */

SL_API void sl_drop_arr(void *p) {
    sl_arr *a = (sl_arr *)p;
    if (a->data && a->buf_kind != SL_ARR_STACK_BUF) {
        sl_slots_op(a->elem_is_ptr, a->esz, a->data, 0, a->len, SL_SLOT_DROP);
        sl_rc_free_block(a->data);
        a->data = NULL;
    }
}

/* A list is a node of the cycle collector's graph like the struct holding
 * it: a cycle through [Node] (a tree with parent links) was never found,
 * since only gc structs were traced, and leaked whole. */
SL_API void sl_visit_arr(void *p, void (*cb)(void *, void *), void *ctx) {
    sl_arr *a = (sl_arr *)p;
    if (!a->data || !sl_slot_has_rc(a->elem_is_ptr, a->esz))
        return;
    for (long long i = 0; i < a->len; i++)
        sl_slot_visit(a->elem_is_ptr, a->esz, a->data + (size_t)i * a->esz,
                      cb, ctx);
}

SL_API void sl_share_arr(void *p) {
    sl_arr *a = (sl_arr *)p;
    sl_slots_op(a->elem_is_ptr, a->esz, a->data, 0, a->len, SL_SLOT_SHARE);
}

SL_API sl_arr *sl_arr_new(size_t esz, int elem_is_ptr) {
    sl_arr *a = (sl_arr *)sl_rc_alloc(sizeof(sl_arr), SL_TID_ARR,
                                      sl_container_flags(elem_is_ptr, esz));
    a->len = 0;
    a->cap = 0;
    a->data = NULL;
    a->esz = esz;
    a->elem_is_ptr = elem_is_ptr;
    return a;
}

SL_API void sl_arr_reserve(sl_arr *a, long long need) {
    if (need <= a->cap) return;
    long long cap = a->cap ? a->cap : 8;
    while (cap < need) cap *= 2;
    if (a->buf_kind == SL_ARR_STACK_BUF) {
        unsigned char *nw = (unsigned char *)sl_rc_alloc((size_t)cap * a->esz, 0, 0);
        if (a->len > 0 && a->data)
            memcpy(nw, a->data, (size_t)a->len * a->esz);
        a->data = nw;
        a->cap = cap;
        a->buf_kind = 0;
        return;
    }
    a->data = (unsigned char *)sl_realloc_buf(a->data, (size_t)cap * a->esz);
    a->cap = cap;
}

SL_API_INLINE void *sl_arr_get(sl_arr *a, long long i, size_t esz, const char *at) {
    if (__builtin_expect(esz != a->esz, 0))
        sl_rt_error("internal: element size mismatch", (long long)esz,
                    (long long)a->esz);
    if (__builtin_expect(i < 0 || i >= a->len, 0))
        sl_rt_error_at("list index out of bounds", i, a->len, at);
    return a->data + (size_t)i * esz;
}

SL_API_INLINE void *sl_arr_at(sl_arr *a, long long i, size_t esz) {
    return a->data + (size_t)i * esz;
}

SL_API void sl_arr_push(sl_arr *a, void *val, size_t esz) {
    if (esz != a->esz)
        sl_rt_error("internal: element size mismatch", (long long)esz,
                    (long long)a->esz);
    void *g = __builtin_expect(sl_rc_is_guarded(a), 0) ? sl_guard_enter(a) : NULL;
    sl_arr_reserve(a, a->len + 1);
    memcpy(a->data + (size_t)a->len * esz, val, esz);
    a->len++;
    if (g)
        sl_guard_leave(g);
}

SL_API void *sl_arr_pop(sl_arr *a, size_t esz) {
    if (esz != a->esz)
        sl_rt_error("internal: element size mismatch", (long long)esz,
                    (long long)a->esz);
    if (a->len == 0) sl_rt_error("pop from empty list", 0, 0);
    if (__builtin_expect(sl_rc_is_guarded(a), 0)) {
        void *g = sl_guard_enter(a);
        a->len--;
        sl_slot_moves_out(a, a->elem_is_ptr, esz, a->data + (size_t)a->len * esz);
        sl_guard_leave(g);
    } else {
        a->len--;
    }
    return a->data + (size_t)a->len * esz;
}

SL_API sl_arr *sl_arr_from(void *buf, long long n, size_t esz, int elem_is_ptr) {
    sl_arr *a = sl_arr_new(esz, elem_is_ptr);
    sl_arr_reserve(a, n);
    if (n > 0) memcpy(a->data, buf, (size_t)n * esz);
    a->len = n;
    return a;
}

SL_API sl_arr *sl_arr_slice(sl_arr *a, long long s, long long e) {
    if (s < 0) s = 0;
    if (e > a->len) e = a->len;
    if (e < s) e = s;
    sl_arr *r = sl_arr_new(a->esz, a->elem_is_ptr);
    sl_arr_reserve(r, e - s);
    if (e > s) {
        memcpy(r->data, a->data + (size_t)s * a->esz,
               (size_t)(e - s) * a->esz);
        sl_slots_op(r->elem_is_ptr, r->esz, r->data, 0, e - s, SL_SLOT_RETAIN);
    }
    r->len = e - s;
    return r;
}

SL_API sl_arr *sl_arr_concat(sl_arr *a, sl_arr *b) {
    if (a->esz != b->esz)
        sl_rt_error("cannot concatenate lists of different element types",
                    (long long)a->esz, (long long)b->esz);
    sl_arr *r = sl_arr_new(a->esz, a->elem_is_ptr);
    sl_arr_reserve(r, a->len + b->len);
    if (a->len) memcpy(r->data, a->data, (size_t)a->len * a->esz);
    if (b->len)
        memcpy(r->data + (size_t)a->len * a->esz, b->data,
               (size_t)b->len * b->esz);
    r->len = a->len + b->len;
    sl_slots_op(r->elem_is_ptr, r->esz, r->data, 0, r->len, SL_SLOT_RETAIN);
    return r;
}

/* ---- maps: open-addressing hash tables ---- */

/* SL_DEV_DECL_BEGIN */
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
/* SL_DEV_DECL_END */

/* Map hashing, eight bytes at a time with a murmur3-style finish. The
 * byte-at-a-time FNV-1a this replaces cost a multiply per byte, and its
 * low bits -- the ones that pick a slot -- mixed poorly. Word reads make
 * the result differ between little and big endian: it never leaves the
 * process, and iteration follows insertion order, not hashes. */
static unsigned long long sl_hash_mix(unsigned long long h) {
    h ^= h >> 33;
    h *= 0xff51afd7ed558ccdULL;
    h ^= h >> 33;
    h *= 0xc4ceb9fe1a85ec53ULL;
    h ^= h >> 33;
    return h;
}

static unsigned long long sl_hash_bytes(const unsigned char *p, size_t n) {
    unsigned long long h = 0x9E3779B97F4A7C15ULL ^ (unsigned long long)n;
    while (n >= 8) {
        unsigned long long w;
        memcpy(&w, p, 8);
        h = (h ^ w) * 0xff51afd7ed558ccdULL;
        h ^= h >> 32;
        p += 8;
        n -= 8;
    }
    unsigned long long w = 0;
    memcpy(&w, p, n);
    return sl_hash_mix(h ^ w);
}

static unsigned long long sl_hash_str(const char *s) {
    return sl_hash_bytes((const unsigned char *)s, strlen(s));
}

static unsigned long long sl_map_hash(const sl_map *m, const void *k) {
    if (m->kstr)
        return sl_hash_str(*(const char *const *)k);
    if (m->ksz == 8) {
        unsigned long long w;
        memcpy(&w, k, 8);
        return sl_hash_mix(w ^ 0x9E3779B97F4A7C15ULL);
    }
    return sl_hash_bytes((const unsigned char *)k, m->ksz);
}

/* A slot's state byte: 0 when empty, otherwise the top seven bits of its
 * key's hash with the high bit set. A probe compares keys only where the
 * tag matches, so a string key is strcmp'd against about one key in 128
 * of those it passes instead of every one. Slots come from the hash's low
 * bits, so the tag is independent of the slot. */
static unsigned char sl_map_tag(unsigned long long h) {
    return (unsigned char)(0x80 | (h >> 57));
}

/* The op on every live entry's key and value. The order array runs to
 * olen and holds -1 where a key was deleted: walking [0, count) instead,
 * as this did, read order[] == -1 -- the word before the keys buffer --
 * as an entry, and never reached the last entries of a map that had seen
 * a delete. Those leaked, and were not shared when the map was. */
static void sl_map_entries_op(sl_map *m, int op) {
    if (!m->order || m->count <= 0)
        return;
    int on_k = m->keys && sl_slot_has_rc(m->key_is_ptr, m->ksz);
    int on_v = m->vals && sl_slot_has_rc(m->val_is_ptr, m->vsz);
    if (!on_k && !on_v)
        return;
    for (long long i = 0; i < m->olen; i++) {
        long long slot = m->order[i];
        if (slot < 0)
            continue;
        if (on_k)
            sl_slot_op(m->key_is_ptr, m->ksz,
                       m->keys + (size_t)slot * m->ksz, op);
        if (on_v)
            sl_slot_op(m->val_is_ptr, m->vsz,
                       m->vals + (size_t)slot * m->vsz, op);
    }
}

SL_API void sl_drop_map(void *p) {
    sl_map *m = (sl_map *)p;
    sl_map_entries_op(m, SL_SLOT_DROP);
    if (m->keys)  { sl_rc_free_block(m->keys);  m->keys = NULL; }
    if (m->vals)  { sl_rc_free_block(m->vals);  m->vals = NULL; }
    if (m->state) { sl_rc_free_block(m->state); m->state = NULL; }
    if (m->order) { sl_rc_free_block(m->order); m->order = NULL; }
    if (m->pos)   { sl_rc_free_block(m->pos);   m->pos = NULL; }
}

SL_API void sl_visit_map(void *p, void (*cb)(void *, void *), void *ctx) {
    sl_map *m = (sl_map *)p;
    if (!m->order || m->count <= 0)
        return;
    int on_k = m->keys && sl_slot_has_rc(m->key_is_ptr, m->ksz);
    int on_v = m->vals && sl_slot_has_rc(m->val_is_ptr, m->vsz);
    for (long long i = 0; i < m->olen && (on_k || on_v); i++) {
        long long slot = m->order[i];
        if (slot < 0)
            continue;
        if (on_k)
            sl_slot_visit(m->key_is_ptr, m->ksz,
                          m->keys + (size_t)slot * m->ksz, cb, ctx);
        if (on_v)
            sl_slot_visit(m->val_is_ptr, m->vsz,
                          m->vals + (size_t)slot * m->vsz, cb, ctx);
    }
}

SL_API void sl_share_map(void *p) {
    sl_map_entries_op((sl_map *)p, SL_SLOT_SHARE);
}

SL_API sl_map *sl_map_new(size_t ksz, size_t vsz, int kstr,
                           int key_is_ptr, int val_is_ptr) {
    sl_map *m = (sl_map *)sl_rc_alloc(
        sizeof(sl_map), SL_TID_MAP,
        (uint8_t)(sl_container_flags(key_is_ptr, ksz) |
                  sl_container_flags(val_is_ptr, vsz)));
    m->count = 0;
    m->cap = 8;
    m->ksz = ksz;
    m->vsz = vsz;
    m->kstr = kstr;
    m->key_is_ptr = key_is_ptr;
    m->val_is_ptr = val_is_ptr;
    m->keys = (unsigned char *)sl_alloc(8 * ksz);
    m->vals = (unsigned char *)sl_alloc(8 * vsz);
    m->state = (unsigned char *)sl_alloc(8);
    m->order = (int *)sl_alloc(8 * sizeof(int));
    m->pos = (int *)sl_alloc(8 * sizeof(int));
    m->olen = 0;
    return m;
}

/* Probe for a key: returns its slot if present, or -(slot)-1 for
 * the first empty slot where it could be inserted. */
static long long sl_map_probe(sl_map *m, const void *k,
                              unsigned long long h) {
    long long mask = m->cap - 1;
    long long i = (long long)(h & (unsigned long long)mask);
    unsigned char tag = sl_map_tag(h);
    for (;;) {
        unsigned char st = m->state[i];
        if (!st)
            return -i - 1;
        if (st == tag) {
            void *kk = m->keys + (size_t)i * m->ksz;
            int eq = m->kstr
                        ? !strcmp(*(const char **)kk, *(const char *const *)k)
                        : memcmp(kk, k, m->ksz) == 0;
            if (eq)
                return i;
        }
        i = (i + 1) & mask;
    }
}

static void sl_map_grow(sl_map *map) {
    /* Bracketed entry-to-return: the four buffer allocations below go
     * through malloc (AGENTS.md: libc calls under async preemption), and
     * between the first and the rehash ok/ov/oorder hold the only copies
     * of every inserted entry -- m itself names the new, empty buffers.
     * (Under the removed tracing collector, an unbracketed grow once let
     * another task's collection sweep a key mid-rehash.) */
    sl_rt_preempt_disable();
    /* Filled on the side and put in place in one step, so that whoever
     * reads the map under its guard finds it whole. */
    sl_map bigger = *map, *m = &bigger;
    long long old_cap = m->cap;
    if (old_cap * 2 > 2147483647LL)
        sl_rt_error("map too large: slots", old_cap * 2, 2147483647LL);
    unsigned char *ok = m->keys, *ov = m->vals;
    unsigned char *ost = m->state;
    long long oolen = m->olen;
    int *oorder = m->order;
    int *opos = m->pos;
    (void)opos;
    if (oolen != m->count) {
        long long first_gap = 0;
        while (first_gap < oolen && oorder[first_gap] >= 0)
            first_gap++;
    }
    m->cap = old_cap * 2;
    m->count = 0;
    /* Owned: m may already be old (see sl_alloc_owned). */
    m->keys = (unsigned char *)sl_alloc((size_t)m->cap * m->ksz);
    m->vals = (unsigned char *)sl_alloc((size_t)m->cap * m->vsz);
    m->state = (unsigned char *)sl_alloc((size_t)m->cap);
    m->order = (int *)sl_alloc((size_t)m->cap * sizeof(int));
    m->pos = (int *)sl_alloc((size_t)m->cap * sizeof(int));
    (void)ost;
    /* reinsert in insertion order so iteration stays deterministic */
    for (long long i = 0; i < oolen; i++) {
        long long slot = oorder[i];
        if (slot < 0)
            continue;
        void *k = ok + (size_t)slot * m->ksz;
        void *v = ov + (size_t)slot * m->vsz;
        unsigned long long h = sl_map_hash(m, k);
        long long s = -sl_map_probe(m, k, h) - 1;
        memcpy(m->keys + (size_t)s * m->ksz, k, m->ksz);
        memcpy(m->vals + (size_t)s * m->vsz, v, m->vsz);
        m->state[s] = sl_map_tag(h);
        m->pos[s] = (int)m->count;
        m->order[m->count++] = (int)s;
    }
    m->olen = m->count;
    if (__builtin_expect(sl_rc_is_guarded(map), 0)) {
        void *guard = sl_guard_enter(map);
        sl_rc_unmark(map); /* every entry has moved */
        *map = bigger;
        sl_guard_leave(guard);
    } else {
        *map = bigger;
    }
    if (ok)     sl_rc_free_block(ok);
    if (ov)     sl_rc_free_block(ov);
    if (ost)    sl_rc_free_block(ost);
    if (oorder) sl_rc_free_block(oorder);
    if (opos)   sl_rc_free_block(opos);
    sl_rt_preempt_enable();
}

/* Squeeze the gaps deletes left out of the order array, keeping order.
 * Called when an append finds it full; the load factor keeps count under
 * 3/4 of cap, so at least cap/4 gaps go each time and the copy is
 * amortized O(1) per delete. Entries before the first gap stay put; the
 * ones after it move down. Inside the caller's preempt bracket. */
static void sl_map_compact(sl_map *m) {
    long long w = 0;
    while (w < m->olen && m->order[w] >= 0)
        w++;
    for (long long i = w; i < m->olen; i++) {
        int slot = m->order[i];
        if (slot < 0)
            continue;
        m->order[w] = slot;
        m->pos[slot] = (int)w;
        w++;
    }
    m->olen = w;
}

/* Room for one slot's value taken out of a map, to be released once the
 * guard is let go: on the stack unless the value is a large struct. */
typedef struct {
    _Alignas(16) unsigned char small[128];
    unsigned char *big;
} sl_slot_buf;

static unsigned char *sl_slot_buf_get(sl_slot_buf *b, size_t sz) {
    b->big = sz > sizeof b->small ? (unsigned char *)sl_alloc(sz) : NULL;
    return b->big ? b->big : b->small;
}

static void sl_slot_buf_done(sl_slot_buf *b) {
    if (b->big)
        sl_rc_free_block(b->big);
}

SL_API void sl_map_put(sl_map *m, const void *k, const void *v) {
    /* Bracketed entry-to-every-return -- not just sl_map_grow's own
     * internal bracket. Between sl_map_probe finding an empty slot and
     * this function committing it (m->state[s]=1,
     * m->order[m->count++]=s) the map is mid-update, and the key and
     * value copies can allocate; bracketing the whole function keeps
     * that one multi-step sequence free of async preemption. */
    sl_rt_preempt_disable();
    void *g = NULL;
    unsigned long long h = sl_map_hash(m, k);
    if ((m->count + 1) * 4 >= m->cap * 3)
        sl_map_grow(m);
    long long s = sl_map_probe(m, k, h);
    if (s >= 0) {
        /* An update: the caller handed the map a reference to the key and
           to the value (retained, or fresh). The map keeps the key it
           already has, so the incoming one's reference is released, and so
           is the overwritten value's. Retained first, so m[k] = m[k] and a
           key that is the stored key itself both keep their value. */
        unsigned char *slot = m->vals + (size_t)s * m->vsz;
        if (__builtin_expect(sl_rc_is_guarded(m), 0)) {
            /* The collector may be reading the map: swap the value under
               the guard, release the old one after it. */
            sl_slot_buf old;
            unsigned char *op = sl_slot_buf_get(&old, m->vsz);
            g = sl_guard_enter(m);
            memcpy(op, slot, m->vsz);
            memcpy(slot, v, m->vsz);
            sl_guard_leave(g);
            sl_slot_op(m->val_is_ptr, m->vsz, op, SL_SLOT_DROP);
            sl_slot_buf_done(&old);
        } else {
            sl_slot_op(m->val_is_ptr, m->vsz, slot, SL_SLOT_DROP);
            memcpy(slot, v, m->vsz);
        }
        sl_slot_op(m->key_is_ptr, m->ksz, (void *)k, SL_SLOT_DROP);
        sl_rt_preempt_enable();
        return;
    }
    s = -s - 1;
    if (__builtin_expect(sl_rc_is_guarded(m), 0))
        g = sl_guard_enter(m);
    memcpy(m->keys + (size_t)s * m->ksz, k, m->ksz);
    memcpy(m->vals + (size_t)s * m->vsz, v, m->vsz);
    m->state[s] = sl_map_tag(h);
    if (m->olen == m->cap)
        sl_map_compact(m);
    m->pos[s] = (int)m->olen;
    m->order[m->olen++] = (int)s;
    m->count++;
    if (g)
        sl_guard_leave(g);
    sl_rt_preempt_enable();
}

SL_API void *sl_map_get(sl_map *m, const void *k) {
    unsigned long long h = sl_map_hash(m, k);
    long long s = sl_map_probe(m, k, h);
    if (s < 0)
        return NULL;
    return m->vals + (size_t)s * m->vsz;
}

SL_API int sl_map_has(sl_map *m, const void *k) {
    return sl_map_get(m, k) != NULL;
}

/* The slot a key hashes to before any probing. */
static long long sl_map_home(sl_map *m, const void *k) {
    unsigned long long h = sl_map_hash(m, k);
    return (long long)(h & (unsigned long long)(m->cap - 1));
}

/* The order entry naming `slot` now names `to`. */
static void sl_map_order_move(sl_map *m, long long slot, long long to) {
    int at = m->pos[slot];
    m->order[at] = (int)to;
    m->pos[to] = at;
}

/* Deletion from a linear-probing table cannot just empty the slot: every
 * key stored past it in the same probe run was placed there because this
 * slot was taken, and sl_map_probe stops at the first empty slot, so an
 * emptied slot hid them -- has() said no, a delete of them did nothing,
 * and m[k] = v stored k a second time. Deleting 300 of 3000 keys lost
 * 240 of the rest (tests/map_delete). This is the backward shift (Knuth,
 * TAOCP 6.4, Algorithm R): walk the run after the hole, and move back
 * into it every entry whose home slot does not lie cyclically between the
 * hole and where the entry sits, so that every key stays reachable from
 * its home without tombstones. A moved entry keeps its position in the
 * order array (only the slot it names changes), so iteration order is
 * untouched. The deleted key's own order entry becomes a gap (-1). */
SL_API void sl_map_del(sl_map *m, const void *k) {
    /* Bracketed entry-to-every-return -- same
     * reasoning as sl_map_put's own bracket just above. */
    sl_rt_preempt_disable();
    unsigned long long h = sl_map_hash(m, k);
    long long s = sl_map_probe(m, k, h);
    if (s < 0) {
        sl_rt_preempt_enable();
        return;
    }
    /* The map's own references to the entry. The caller's key is only
       borrowed for the lookup. */
    void *g = NULL;
    sl_slot_buf kb, vb;
    unsigned char *kp = NULL, *vp = NULL;
    if (__builtin_expect(sl_rc_is_guarded(m), 0)) {
        /* As in sl_map_put: taken out under the guard, released after. */
        kp = sl_slot_buf_get(&kb, m->ksz);
        vp = sl_slot_buf_get(&vb, m->vsz);
        g = sl_guard_enter(m);
        sl_rc_unmark(m); /* entries below move between slots */
        memcpy(kp, m->keys + (size_t)s * m->ksz, m->ksz);
        memcpy(vp, m->vals + (size_t)s * m->vsz, m->vsz);
    } else {
        sl_slot_op(m->key_is_ptr, m->ksz, m->keys + (size_t)s * m->ksz,
                   SL_SLOT_DROP);
        sl_slot_op(m->val_is_ptr, m->vsz, m->vals + (size_t)s * m->vsz,
                   SL_SLOT_DROP);
    }
    m->order[m->pos[s]] = -1;
    m->count--;
    if (m->count == 0)
        m->olen = 0;
    long long mask = m->cap - 1;
    long long hole = s;
    long long j = s;
    for (;;) {
        j = (j + 1) & mask;
        if (!m->state[j])
            break;
        long long home = sl_map_home(m, m->keys + (size_t)j * m->ksz);
        /* Stays if its home is in (hole, j], cyclically: probing from
         * there reaches j without crossing the hole. */
        int stays = hole <= j ? (hole < home && home <= j)
                              : (hole < home || home <= j);
        if (stays)
            continue;
        memcpy(m->keys + (size_t)hole * m->ksz,
               m->keys + (size_t)j * m->ksz, m->ksz);
        memcpy(m->vals + (size_t)hole * m->vsz,
               m->vals + (size_t)j * m->vsz, m->vsz);
        m->state[hole] = m->state[j];
        sl_map_order_move(m, j, hole);
        hole = j;
    }
    m->state[hole] = 0;
    if (g) {
        sl_guard_leave(g);
        sl_slot_op(m->key_is_ptr, m->ksz, kp, SL_SLOT_DROP);
        sl_slot_op(m->val_is_ptr, m->vsz, vp, SL_SLOT_DROP);
        sl_slot_buf_done(&kb);
        sl_slot_buf_done(&vb);
    }
    sl_rt_preempt_enable();
}

/* ---- strings ---- */

SL_API char *sl_strdup(const char *s) {
    size_t n = strlen(s) + 1;
    char *p = (char *)sl_alloc(n);
    memcpy(p, s, n);
    return p;
}

/* ---- parsing: str -> number ----------------------------------------
 *
 * These return a flag plus an out-parameter rather than a result[T,str]
 * because this file is spliced into the program BEFORE the monomorphized
 * result types exist. The generated code wraps the answer into the right
 * result struct at the call site (see to_int/to_float in expr.c).
 *
 * Strict on purpose. The demos this replaces used libc atoi(), which
 * returns 0 for "abc", 80 for "80x80", and 0 for "", reporting nothing
 * in any of those cases -- so `PORT=abc` silently bound an ephemeral
 * port. Every one of those inputs is an error here, with a message that
 * names the input. That is the whole reason to_int exists rather than
 * an `extern fn atoi`.
 *
 * Rejected deliberately: surrounding whitespace, a lone sign, embedded
 * underscores, "0x" prefixes, and anything after the digits. A caller
 * who wants leniency can trim first; a caller who gets leniency they
 * did not ask for cannot undo it. */

/* ---- user-declared enums --------------------------------------------
 *
 * A slang `enum` is an i32 ordinal at runtime (see src/codegen/enum.c);
 * each declared enum gets one static `sl_en_<pkg>_<Name>_names[]` /
 * `_values[]` pair emitted alongside it (emit_enum_tables), and every
 * generated call into these three helpers passes that enum's own pair.
 * Ordinals are not guaranteed contiguous (explicit '= N' values may
 * leave gaps), so this is a linear scan, not an array index -- fine at
 * the sizes an enum realistically has. from_int/from_str use the same
 * flag-plus-out-param convention as sl_str_parse_int below, for the
 * same reason: the generated call site wraps the answer into the real
 * result[EnumT,str] struct (see the "__enum_from_int"/"__enum_from_str"
 * codegen in expr.c), which doesn't exist yet when this file is
 * spliced in. */

SL_API const char *sl_enum_name(int32_t ord, const char **names,
                                const int32_t *values, int n) {
    for (int i = 0; i < n; i++) {
        if (values[i] == ord)
            return names[i];
    }
    /* Every value of an enum-typed slang expression was produced by
     * this same closed set (a variant literal, or a from_int/from_str
     * lookup that already validated against it) -- reaching here means
     * a codegen bug, not bad input, so this is an internal error, not
     * a user-facing panic. */
    sl_rt_error("internal: enum value has no matching variant", ord, n);
    return NULL; /* unreachable */
}

SL_API int sl_enum_from_int(int32_t v, const int32_t *values, int n,
                            int32_t *out_idx) {
    for (int i = 0; i < n; i++) {
        if (values[i] == v) {
            *out_idx = i;
            return 1;
        }
    }
    return 0;
}

SL_API int sl_enum_from_str(const char *s, const char **names, int n,
                            int32_t *out_idx) {
    for (int i = 0; i < n; i++) {
        if (!strcmp(names[i], s)) {
            *out_idx = i;
            return 1;
        }
    }
    return 0;
}

SL_API int sl_str_parse_int(const char *s, long long *out,
                            const char **err) {
    if (!s || !*s) { *err = "cannot parse an empty string as int"; return 0; }
    const char *p = s;
    int neg = 0;
    if (*p == '+' || *p == '-') { neg = (*p == '-'); p++; }
    if (!*p) { *err = "no digits after the sign"; return 0; }
    unsigned long long acc = 0;
    /* The positive limit is one smaller than the negative one, so the
       bound is computed from the sign rather than assumed symmetric --
       otherwise "-9223372036854775808" is rejected as overflow despite
       being exactly representable. */
    const unsigned long long limit =
        neg ? 9223372036854775808ULL : 9223372036854775807ULL;
    for (; *p; p++) {
        if (*p < '0' || *p > '9') { *err = "not a base-10 integer"; return 0; }
        unsigned d = (unsigned)(*p - '0');
        if (acc > (limit - d) / 10ULL) { *err = "out of range for int"; return 0; }
        acc = acc * 10ULL + d;
    }
    *out = neg ? -(long long)acc : (long long)acc;
    return 1;
}

SL_API int sl_str_parse_f64(const char *s, double *out, const char **err) {
    if (!s || !*s) { *err = "cannot parse an empty string as float"; return 0; }
    /* strtod accepts "inf", "nan" and hex floats. Those are almost never
       what a config value or a request field meant, and accepting them
       silently turns a typo into a NaN that propagates. */
    for (const char *q = s; *q; q++) {
        char c = *q;
        if (!((c >= '0' && c <= '9') || c == '.' || c == '-' || c == '+' ||
              c == 'e' || c == 'E')) {
            *err = "not a decimal number";
            return 0;
        }
    }
    errno = 0;
    char *end = NULL;
    double v = strtod(s, &end);
    if (end == s) { *err = "not a decimal number"; return 0; }
    if (*end) { *err = "trailing characters after the number"; return 0; }
    if (errno == ERANGE) { *err = "out of range for float"; return 0; }
    *out = v;
    return 1;
}

SL_API char *sl_str_concat(const char *a, const char *b) {
    size_t la = strlen(a), lb = strlen(b);
    char *p = (char *)sl_alloc(la + lb + 1);
    memcpy(p, a, la);
    memcpy(p + la, b, lb);
    p[la + lb] = 0;
    return p;
}

/* sl_str_from_int/_uint/_float's own snprintf
 * call (BEFORE sl_strdup, unlike sl_strdup's own internal calls,
 * which sl_alloc's own bracket already covers) is bracketed
 * directly -- snprintf's libc implementation touches locale state
 * behind its own internal, thread-affine os_unfair_lock, exactly
 * the same vulnerability class as malloc/free (found the same way:
 * sl_str_from_int specifically crashed cc_real_preempt under real
 * load, os_unfair_lock's own 'recursive lock' abort surfacing on a
 * LATER, unrelated snprintf call on the same OS thread after an
 * earlier one was interrupted mid-call and abandoned by a task
 * migrating to a different worker). */
SL_API char *sl_str_from_int(long long v) {
    sl_rt_preempt_disable();
    char buf[32];
    snprintf(buf, sizeof(buf), "%lld", v);
    sl_rt_preempt_enable();
    return sl_strdup(buf);
}

SL_API char *sl_str_from_uint(unsigned long long v) {
    sl_rt_preempt_disable();
    char buf[32];
    snprintf(buf, sizeof(buf), "%llu", v);
    sl_rt_preempt_enable();
    return sl_strdup(buf);
}

/* The shortest text that reads back as exactly `v`, in %g's style ("1" for
 * 1.0, "1e+21", "inf", "nan"). Every float to_str, println, inspect and
 * json.encode goes through this or sl_fmt_f32. They used "%g" -- six
 * significant digits -- so 500002000000.0 printed as 5.00002e+11, 0.1+0.2
 * as 0.3, and a float sent through json.encode came back a different
 * number.
 *
 * The digits come from Ryu (runtime/sl_ryu.c), about 75 ns a float. This
 * used to search for them: snprintf at 15, 16 and 17 digits, each read
 * back with strtod, about a microsecond. The output is the same text,
 * except where the search was not shortest -- subnormals and some powers
 * of two, where Ryu's is shorter and still reads back exactly. */

/* NaN and the infinities, spelled out rather than left to printf: x86-64
 * makes 0.0 / 0.0 a NaN with its sign bit set, which glibc prints as
 * "-nan" and macOS as "nan". A NaN's sign means nothing, so it is "nan"
 * everywhere. */
static int sl_fmt_special(char *buf, size_t cap, double v) {
    if (v != v)
        snprintf(buf, cap, "nan");
    else if (v - v != 0)
        snprintf(buf, cap, v < 0 ? "-inf" : "inf");
    else
        return 0;
    return 1;
}

static void sl_fmt_f64(char *buf, size_t cap, double v) {
    if (sl_fmt_special(buf, cap, v)) /* no digits to choose */
        return;
    sl_ryu_f64(buf, cap, v);
}

/* The same for an f32: its own neighbours decide its digits, so 0.1 as an
 * f32 is "0.1" and not the 17 digits of its value widened to a double. */
static void sl_fmt_f32(char *buf, size_t cap, float v) {
    if (sl_fmt_special(buf, cap, (double)v))
        return;
    sl_ryu_f32(buf, cap, v);
}

SL_API char *sl_str_from_float(double v) {
    sl_rt_preempt_disable();
    char buf[64];
    sl_fmt_f64(buf, sizeof(buf), v);
    sl_rt_preempt_enable();
    return sl_strdup(buf);
}

SL_API char *sl_str_from_f32(float v) {
    sl_rt_preempt_disable();
    char buf[64];
    sl_fmt_f32(buf, sizeof(buf), v);
    sl_rt_preempt_enable();
    return sl_strdup(buf);
}

/* println / print of a float: formatted on the stack, no allocation. */
SL_API void sl_print_f64(double v, int newline) {
    sl_rt_preempt_disable();
    char buf[64];
    sl_fmt_f64(buf, sizeof(buf), v);
    fputs(buf, stdout);
    if (newline)
        fputc('\n', stdout);
    sl_rt_preempt_enable();
}

SL_API void sl_print_f32(float v, int newline) {
    sl_rt_preempt_disable();
    char buf[64];
    sl_fmt_f32(buf, sizeof(buf), v);
    fputs(buf, stdout);
    if (newline)
        fputc('\n', stdout);
    sl_rt_preempt_enable();
}

SL_API char *sl_str_from_bool(bool v) {
    return sl_strdup(v ? "true" : "false");
}

SL_API char *sl_str_from_fault(sl_fault f) {
    const char *d = f.detail ? f.detail : "";
    const char *op = f.op ? f.op : "";
    if (!op[0] && f.code == 0)
        return sl_strdup(d);
    sl_rt_preempt_disable();
    char buf[256];
    /* f.code is an errno wherever it is set at all (every producer is a
       syscall wrapper), so render it as the text a person can act on.
       "listen: Address already in use" tells you to change the port;
       "listen io (code 48)" makes you look 48 up. */
    if (op[0] && f.code != 0)
        snprintf(buf, sizeof(buf), "%s: %s", op, strerror(f.code));
    else if (op[0])
        snprintf(buf, sizeof(buf), "%s %s", op, d);
    else
        snprintf(buf, sizeof(buf), "%s: %s", d, strerror(f.code));
    sl_rt_preempt_enable();
    return sl_strdup(buf);
}

SL_API void sl_fault_print(sl_fault f, int newline) {
    char *s = sl_str_from_fault(f);
    if (newline)
        puts(s);
    else
        fputs(s, stdout);
    sl_release_str(s); /* built to print, nobody else's */
}

/* SL_DEV_DECL_BEGIN */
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
/* SL_DEV_DECL_END */

/* The join owns the task's result (or its panic message) until the last
 * reference goes: the spawner's handle, and the task's own until it has
 * finished (the spawn site retains, the trampoline or a panic releases;
 * sl_join_task_done). join_wait and join_err hand out references of
 * their own. */
SL_API void sl_drop_join(void *p) {
    sl_join *j = (sl_join *)p;
    if (j->done && !j->panicked && j->val)
        sl_slot_op(j->val_is_ptr, j->valsz, j->val, SL_SLOT_DROP);
    if (j->err) {
        sl_release_str(j->err);
        j->err = NULL;
    }
    if (!j->inline_only) {
        if (j->val)
            sl_rc_free_block(j->val);
        j->val = NULL;
        pthread_mutex_destroy(&j->mu);
    }
}

/* A join made in place is private to its task, and so is what it holds,
 * until it is handed to another. One from sl_join_new is shared from birth
 * and never comes here: sl_join_finish shares what it holds. */
SL_API void sl_share_join(void *p) {
    sl_join *j = (sl_join *)p;
    if (j->done && !j->panicked && j->val)
        sl_slot_op(j->val_is_ptr, j->valsz, j->val, SL_SLOT_SHARE);
    if (j->err)
        sl_mark_shared_str(j->err);
}

/* The finished task's reference to its join (sl_core.c's panic path; the
 * trampoline releases it in generated code). */
static void sl_join_task_done(void *j) {
    sl_release(j);
}

SL_API sl_join *sl_join_new(size_t valsz, int val_is_ptr) {
    sl_join *j = (sl_join *)sl_rc_alloc(
        sizeof(sl_join), SL_TID_JOIN,
        (uint8_t)(SL_HDR_SHARED |
                  (sl_container_flags(val_is_ptr, valsz) & SL_HDR_TRACED)));
    j->valsz = valsz;
    j->val_is_ptr = val_is_ptr;
    j->val = (unsigned char *)sl_alloc(valsz > 0 ? valsz : 1);
    pthread_mutex_init(&j->mu, NULL);
    return j;
}

/* Lock-free single-object join for joined spawns executed in place via
 * sl_protect_run on the caller's own task: embeds the return slot
 * directly after the mutex-free prefix and skips pthread_mutex_init. */
SL_API sl_join *sl_join_new_inline(size_t valsz, int val_is_ptr) {
    size_t base = (offsetof(sl_join, mu) + 15) & ~(size_t)15;
    sl_join *j = (sl_join *)sl_rc_alloc(base + (valsz > 0 ? valsz : 1),
                                        SL_TID_JOIN, 0);
    j->inline_only = 1;
    j->valsz = valsz;
    j->val_is_ptr = val_is_ptr;
    j->val = (unsigned char *)j + base;
    return j;
}

/* Only ever called by the joined task as it ends -- sl_join_finish from
 * its spawn trampoline, sl_join_fail from a panic -- so this worker is
 * about to take a waiter from its own runnext slot, and waking another
 * worker for it would only race it there (sl_runq_ready_to). That slot
 * holds one task: any others are for whichever worker is free. Every
 * waiter is woken. Only the last to call join_wait was, once, and the rest
 * slept for ever. */
static void sl_join_wake(sl_join *j) {
    sl_task *w = j->waiters;
    if (!w)
        return;
    j->waiters = NULL;
    sl_task *others = w->next; /* read first: a resumed task may run at once */
    sl_task_resume_local(w);
    while ((w = others)) {
        others = w->next;
        sl_task_resume(w);
    }
}

/* Stores the task's value (or nothing) into the join, the first time
 * only, and wakes its waiters. The join takes over the value's
 * references. The value is shared: every waiter gets a reference to it, and
 * the join, itself shared from birth, drops its own on whichever task lets
 * go last. In place there is one task, until the join is handed to another
 * (sl_share_join). */
SL_API void sl_join_finish(sl_join *j, const void *val) {
    if (j->inline_only) {
        if (!j->done) {
            if (val && j->valsz)
                memcpy(j->val, val, j->valsz);
            j->done = 1;
        }
        return;
    }
    if (j->done) /* only this task sets it */
        return;
    /* Before the lock, which the walk is too long to hold, and from the
       join's own copy: `val` is on this task's stack, which moves if the
       walk makes it grow. Nobody reads j->val until done is set. */
    if (val && j->valsz) {
        memcpy(j->val, val, j->valsz);
        sl_slot_op(j->val_is_ptr, j->valsz, j->val, SL_SLOT_SHARE);
    }
    sl_rt_preempt_disable();
    pthread_mutex_lock(&j->mu);
    j->done = 1;
    sl_join_wake(j);
    pthread_mutex_unlock(&j->mu);
    sl_rt_preempt_enable();
}

static void sl_join_fail(void *jp, const char *msg) {
    sl_join *j = (sl_join *)jp;
    if (j->inline_only) {
        char *err = sl_strdup(msg);
        if (!j->done) {
            j->panicked = 1;
            j->err = err;
            j->done = 1;
        } else {
            /* An RC block (sl_strdup): this was free(err), a free() of a
               pointer into the middle of an allocation. */
            sl_release_str(err);
        }
        return;
    }
    sl_rt_preempt_disable();
    /* Allocated before the lock: never allocate holding one. Shared, because
       any number of tasks can wait on this join, and each takes a reference
       (sl_join_err). */
    char *err = sl_strdup(msg);
    sl_mark_shared_str(err);
    pthread_mutex_lock(&j->mu);
    int stored = 0;
    if (!j->done) {
        j->panicked = 1;
        j->err = err;
        stored = 1;
        j->done = 1;
        sl_join_wake(j);
    }
    pthread_mutex_unlock(&j->mu);
    /* already finished: the message has nowhere to go, so drop it */
    if (!stored)
        sl_release_str(err);
    sl_rt_preempt_enable();
}

SL_API int sl_join_wait(sl_join *j, void *out) {
    if (j->inline_only) {
        int ok = !j->panicked;
        if (ok && out && j->valsz) {
            memcpy(out, j->val, j->valsz);
            sl_slot_op(j->val_is_ptr, j->valsz, out, SL_SLOT_RETAIN);
        }
        return ok;
    }
    sl_rt_preempt_disable();
    pthread_mutex_lock(&j->mu);
    while (!j->done) {
        sl_task *self = sl_rt_cur();
        self->next = j->waiters;
        j->waiters = self;
        sl_task_set_wait(self, "join");
        sl_task_park(&j->mu);
        pthread_mutex_lock(&j->mu);
    }
    int ok = !j->panicked;
    if (ok && out && j->valsz) {
        memcpy(out, j->val, j->valsz);
        /* The caller's own reference: the join keeps its, so a second
           join_wait reads the same live value. */
        sl_slot_op(j->val_is_ptr, j->valsz, out, SL_SLOT_RETAIN);
    }
    pthread_mutex_unlock(&j->mu);
    sl_rt_preempt_enable();
    return ok;
}

SL_API char *sl_join_err(sl_join *j) {
    if (!j->err)
        return sl_strdup("task panicked");
    sl_retain_str(j->err); /* the join keeps its own */
    return j->err;
}

/* A joined spawn run in place: `body` (a spawn shape's _inline entry)
 * calls the target and finishes `join` on the CURRENT task, and a panic
 * inside it -- sl_rt_fail, finding t->recover -- fails the join and
 * comes back here instead of ending the task. To the join_wait that
 * follows, which codegen guarantees is the next thing the spawner does
 * (EX_SPAWN.joined), it is the same join either way; what it skips is a
 * task, a stack, two context switches and the run queue.
 *
 * What a panic abandons is restored here: the preemption bracket depth,
 * the join the task was itself reporting to, the panic-unwind chain.
 * Nothing else is: as for a panicking task, no runtime lock is ever held
 * where a user panic can fire. noinline so `rec` is a frame of its own,
 * between the spawner's and the body's. */
SL_API __attribute__((noinline)) void sl_protect_run(void (*body)(void *), void *arg, sl_join *join) {
    sl_recover rec;
    sl_task *t = sl_rt_cur();
    rec.prev = t->recover;
    rec.join = t->join;
    rec.preempt_depth = atomic_load_explicit(&t->preempt_disable_depth,
                                             memory_order_acquire);
    rec.uw_top = t->uw_top;
    rec.in_c = 0;
    if (sl_recover_save(rec.regs) == 0) {
        t->join = join;
        t->recover = &rec;
        body(arg);
        t = SL_RT_TLS_CUR();
        t->recover = rec.prev;
        t->join = rec.join;
        return;
    }
    t = SL_RT_TLS_CUR();
    t->recover = rec.prev;
    t->join = rec.join;
    t->uw_top = rec.uw_top; /* sl_rt_fail unwound to here */
    atomic_store_explicit(&t->preempt_disable_depth, rec.preempt_depth,
                          memory_order_release);
}

/* panic(msg) and assert(c, msg) with a message built for the call
 * ("planned " + label): the message is copied for the report and the
 * temporary released, which nothing would do after a panic. */
SL_API __attribute__((noreturn)) void sl_rt_panic_tmp(const char *msg, const char *at) {
    char buf[1024];
    sl_rt_preempt_disable();
    snprintf(buf, sizeof buf, "%s", msg ? msg : "panic");
    sl_rt_preempt_enable();
    sl_release_str(msg);
    sl_rt_fail(buf, at, "");
}

/* The program's drop functions for SL_UW_DROP_BASE kinds, set once by
   main() before any task runs. */
static void (*const *sl_uw_drops)(void *) = NULL;
static uint32_t sl_uw_ndrops = 0;

SL_API void sl_uw_register_drops(void (*const *table)(void *), uint32_t count) {
    sl_uw_drops = table;
    sl_uw_ndrops = count;
}

/* A panic leaving frames: every frame from the task's innermost down to
 * `stop` (a protected call's, or NULL for the whole task) runs its pending
 * defers, then drops what its registered locals hold, innermost local
 * first. The defers run with the frame still the task's innermost, with
 * preemption back on (a deferred call may block): one that panics in turn
 * unwinds from here, and the frame's other defers still run, since each is
 * disarmed before it is called. The frame is cut from the chain before its
 * locals are dropped: nothing may run with a frame half-dropped still
 * reachable. */
static void sl_uw_unwind(sl_task *t, sl_uw_frame *stop, int run_defers) {
    sl_uw_frame *f;
    while ((f = t->uw_top) && f != stop) {
        if (run_defers) {
            for (int i = f->n - 1; i >= 0; i--) {
                if (f->slots[i].kind != SL_UW_DEFER || !f->slots[i].addr)
                    continue;
                void *st = f->slots[i].addr;
                void (*run)(void *);
                memcpy(&run, st, sizeof run);
                sl_rt_preempt_enable();
                run(st);
                sl_rt_preempt_disable();
            }
        }
        t->uw_top = f->prev;
        for (int i = f->n - 1; i >= 0; i--) {
            sl_uw_slot *s = &f->slots[i];
            void *p = NULL;
            if (s->kind == SL_UW_DEFER)
                continue;
            if (s->kind == SL_UW_STACK_STRUCT || s->kind == SL_UW_STACK_ARR)
                memcpy(&p, s->addr, sizeof p);
            if (s->kind == SL_UW_STACK_STRUCT) {
                if (!p)
                    continue;
                uint16_t tid = sl_hdr_of(p)->type_id;
                if (tid < sl_rc_type_count && sl_rc_type_table[tid].drop)
                    sl_rc_type_table[tid].drop(p);
            } else if (s->kind == SL_UW_STACK_ARR) {
                if (p)
                    sl_drop_arr(p);
            } else if (s->kind <= SL_UW_DROP_BASE) {
                uint32_t di = (uint32_t)(SL_UW_DROP_BASE - s->kind);
                if (s->addr && di < sl_uw_ndrops)
                    sl_uw_drops[di](s->addr);
            } else {
                sl_slot_op(s->kind, s->size, s->addr, SL_SLOT_DROP);
            }
        }
        f->n = 0;
    }
    t->uw_top = stop;
}

/* ---- user program ---- */

