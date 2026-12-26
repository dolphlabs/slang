/* slang functions that C calls. Spliced in only when a program names one
 * where an `extern fn(..)` is expected; codegen/callback.c writes the C
 * entry function each of them gets. */

typedef struct {
    pthread_mutex_t mu;
    pthread_cond_t cv;
    int done;
    void (*fn)(void *);
    void *arg;
} sl_cb_job;

/* The task a call from a thread of C's own runs as. */
static void sl_cb_task(void *raw) {
    sl_cb_job *j = (sl_cb_job *)raw;
    /* a panic is reported, and leaves the result zero */
    sl_protect_run(j->fn, j->arg, NULL);
    sl_orc_task_done();
    sl_rt_active_spawns_dec();
    sl_rt_preempt_disable();
    pthread_mutex_lock(&j->mu);
    j->done = 1;
    pthread_cond_signal(&j->cv);
    pthread_mutex_unlock(&j->mu); /* j is gone from here */
    sl_task *t = SL_RT_TLS_CUR();
    SL_SWITCH_TO_NATIVE(t);
    sl_ctx_switch(&t->rsp, SL_RT_TLS_NATIVE_RSP());
    abort(); /* never resumed */
}

static void sl_cb_from_thread(void (*fn)(void *), void *arg) {
    sl_cb_job j = {PTHREAD_MUTEX_INITIALIZER, PTHREAD_COND_INITIALIZER, 0, fn,
                   arg};
    /* a current task for this thread, which allocates nothing: there is no
       cache to flush when it ends */
    sl_rt_register_thread();
    sl_rt_active_spawns_inc();
    sl_task_submit(sl_cb_task, &j);
    pthread_mutex_lock(&j.mu);
    while (!j.done)
        pthread_cond_wait(&j.cv, &j.mu);
    pthread_mutex_unlock(&j.mu);
    pthread_mutex_destroy(&j.mu);
    pthread_cond_destroy(&j.cv);
}

/* On the worker, with C's frames under this one: a panic comes back here
 * rather than cross them, and goes on when C returns (sl_rt_extern_call).
 * noinline so `rec` is a frame of its own, as in sl_protect_run. */
static __attribute__((noinline)) void sl_cb_run(sl_task *t, void (*fn)(void *),
                                                void *arg) {
    sl_recover rec;
    rec.prev = t->recover;
    rec.join = t->join;
    rec.preempt_depth = atomic_load_explicit(&t->preempt_disable_depth,
                                             memory_order_relaxed);
    rec.uw_top = t->uw_top;
    rec.in_c = 1;
    if (sl_recover_save(rec.regs) == 0) {
        t->recover = &rec;
        t->in_callback++;
        fn(arg);
        t = SL_RT_TLS_CUR();
    } else {
        t = SL_RT_TLS_CUR();
        t->uw_top = rec.uw_top;
        atomic_store_explicit(&t->preempt_disable_depth, rec.preempt_depth,
                              memory_order_release);
    }
    t->in_callback--;
    t->recover = rec.prev;
    t->join = rec.join;
}

/* `why`, when set, says that the function may wait, which it cannot do with
 * C's frames on the worker's stack. */
SL_API void sl_rt_callback(void (*fn)(void *), void *arg, const char *why) {
    sl_task *t = sl_rt_cur();
    if (!t || !t->stack_base) {
        sl_cb_from_thread(fn, arg);
        return;
    }
    if (t->cb_fail) /* an earlier one panicked in this same call */
        return;
    if (why) {
        t->cb_fail = sl_cb_fail_new(why, "");
        return;
    }
    sl_cb_run(t, fn, arg);
}
