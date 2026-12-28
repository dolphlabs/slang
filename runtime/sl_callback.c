/* slang functions that C calls. Spliced in only when a program names one
 * where an `extern fn(..)` is expected, or defines an `extern fn` with a
 * body; codegen/callback.c and codegen/export.c write the C function each
 * of them gets. */

#ifndef SL_CALLBACK_H
#include "sl_callback.h"
#endif

typedef struct {
    pthread_mutex_t mu;
    pthread_cond_t cv;
    int done;
    void (*fn)(void *);
    void (*fini)(void *); /* after fn, a panic in it included; or NULL */
    void *arg;
    sl_cb_fail *fail;
} sl_cb_job;

static void sl_cb_run(sl_task *t, void (*fn)(void *), void *arg, int on_worker);

/* The task a call from a thread of C's own runs as. */
static void sl_cb_task(void *raw) {
    sl_cb_job *j = (sl_cb_job *)raw;
    sl_task *self = sl_rt_cur();
    sl_cb_run(self, j->fn, j->arg, 0);
    j->fail = self->cb_fail;
    self->cb_fail = NULL;
    if (j->fini)
        j->fini(j->arg);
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

/* Returns what a panic said, or NULL. */
static sl_cb_fail *sl_cb_from_thread(void (*fn)(void *), void (*fini)(void *),
                                     void *arg) {
    sl_cb_job j = {PTHREAD_MUTEX_INITIALIZER, PTHREAD_COND_INITIALIZER, 0, fn,
                   fini, arg, NULL};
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
    return j.fail;
}

/* A panic in fn comes back here, into t->cb_fail. On the worker C's frames
 * are under this one: it cannot cross them, and goes on when C returns
 * (sl_rt_extern_call).
 * noinline so `rec` is a frame of its own, as in sl_protect_run. */
static __attribute__((noinline)) void sl_cb_run(sl_task *t, void (*fn)(void *),
                                                void *arg, int on_worker) {
    sl_recover rec;
    rec.prev = t->recover;
    rec.join = t->join;
    rec.preempt_depth = atomic_load_explicit(&t->preempt_disable_depth,
                                             memory_order_relaxed);
    rec.uw_top = t->uw_top;
    rec.in_c = 1;
    if (sl_recover_save(rec.regs) == 0) {
        t->recover = &rec;
        t->in_callback += on_worker;
        fn(arg);
        t = SL_RT_TLS_CUR();
    } else {
        t = SL_RT_TLS_CUR();
        t->uw_top = rec.uw_top;
        atomic_store_explicit(&t->preempt_disable_depth, rec.preempt_depth,
                              memory_order_release);
    }
    t->in_callback -= on_worker;
    t->recover = rec.prev;
    t->join = rec.join;
}

/* `why`, when set, says that the function may wait, which it cannot do with
 * C's frames on the worker's stack. */
SL_API void sl_rt_callback(void (*fn)(void *), void *arg, const char *why) {
    sl_task *t = sl_rt_cur();
    if (!t || !t->stack_base) {
        sl_cb_fail *f = sl_cb_from_thread(fn, NULL, arg);
        if (f) /* nothing else would show it; the result is zero */
            fprintf(stderr, "slang: task panicked: %s%s%s\n", f->loc,
                    f->detail[0] ? " " : "", f->detail);
        free(f);
        return;
    }
    if (t->cb_fail) /* an earlier one panicked in this same call */
        return;
    if (why) {
        t->cb_fail = sl_cb_fail_new(why, "");
        return;
    }
    sl_cb_run(t, fn, arg, 1);
}

/* ---- `extern fn` with a body: C calls it by name ---- */

/* C's own copies, which it frees. */
static void *sl_export_copy(const void *p, size_t n) {
    sl_rt_preempt_disable();
    char *c = (char *)malloc(n + 1);
    if (c) {
        memcpy(c, p, n);
        c[n] = 0;
    }
    sl_rt_preempt_enable();
    if (!c)
        sl_rt_panic("out of memory returning a value to C", "");
    return c;
}

SL_API char *sl_export_str(const char *s) {
    return (char *)sl_export_copy(s, strlen(s));
}

SL_API void *sl_export_bytes(const sl_bytes *b, size_t *n) {
    *n = (size_t)b->len;
    return sl_export_copy(b->ptr, *n);
}

/* What a panic said, as a string for C to free. */
static char *sl_export_fail(sl_cb_fail *f) {
    size_t n = strlen(f->loc), d = strlen(f->detail);
    char *s = (char *)malloc(n + d + 2);
    if (!s)
        abort();
    memcpy(s, f->loc, n);
    if (d)
        s[n++] = ' ';
    memcpy(s + n, f->detail, d + 1);
    free(f);
    return s;
}

/* From a function with no error to return: there is no honest value. */
SL_API __attribute__((noreturn)) void sl_export_die(const char *name, char *fail) {
    fprintf(stderr, "slang: %s panicked: %s\n", name, fail);
    abort();
}

#ifdef SL_LIB
static char *sl_lib_enter(void);
static void sl_lib_leave(void);
#endif

/* Returns what went wrong, malloc'd, or NULL. */
SL_API char *sl_rt_export(void (*fn)(void *), void (*fini)(void *), void *arg,
                          const char *why) {
    sl_task *t = sl_rt_cur();
    sl_cb_fail *f;
    if (t && t->stack_base) {
        /* the C that slang is calling, calling back */
        if (why)
            return sl_export_fail(sl_cb_fail_new(why, ""));
        sl_cb_fail *before = t->cb_fail;
        t->cb_fail = NULL;
        sl_cb_run(t, fn, arg, 1);
        f = t->cb_fail;
        t->cb_fail = before;
        fini(arg);
    } else {
#ifdef SL_LIB
        char *refused = sl_lib_enter();
        if (refused)
            return refused;
#endif
        f = sl_cb_from_thread(fn, fini, arg);
#ifdef SL_LIB
        sl_lib_leave();
#endif
    }
    return f ? sl_export_fail(f) : NULL;
}

#ifdef SL_LIB
/* ---- A library: the runtime inside someone else's process ----
 *
 * It starts on the first call, installs no signal handlers, and runs on
 * threads that block signals, so the host's go to the host's threads. */

static void sl_lib_boot(void); /* generated: what a program's main does */

static pthread_once_t sl_lib_once = PTHREAD_ONCE_INIT;
static pthread_mutex_t sl_lib_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t sl_lib_idle = PTHREAD_COND_INITIALIZER;
static long sl_lib_calls;      /* running; under sl_lib_mu */
static int sl_lib_started;     /* under sl_lib_mu */
static int sl_lib_stopped;     /* under sl_lib_mu */
static atomic_int sl_lib_forked;

static void sl_lib_in_child(void) { atomic_store(&sl_lib_forked, 1); }

static void sl_lib_start(void) {
    pthread_atfork(NULL, NULL, sl_lib_in_child);
    sl_lib_boot();
}

static char *sl_lib_say(const char *s) {
    char *c = strdup(s);
    if (!c)
        abort();
    return c;
}

static char *sl_lib_enter(void) {
    /* before any lock: the parent may have held them, or been starting */
    if (atomic_load(&sl_lib_forked))
        return sl_lib_say("this process was forked after the library started, "
                          "and its threads did not come along; make the first "
                          "call after the fork");
    pthread_mutex_lock(&sl_lib_mu);
    int stopped = sl_lib_stopped;
    if (!stopped) {
        sl_lib_calls++;
        sl_lib_started = 1;
    }
    pthread_mutex_unlock(&sl_lib_mu);
    if (stopped)
        return sl_lib_say("the library was stopped");
    pthread_once(&sl_lib_once, sl_lib_start);
    return NULL;
}

static void sl_lib_leave(void) {
    pthread_mutex_lock(&sl_lib_mu);
    if (--sl_lib_calls == 0)
        pthread_cond_broadcast(&sl_lib_idle);
    pthread_mutex_unlock(&sl_lib_mu);
}

/* Lets running calls finish, then ends the threads. Tasks the library
 * spawned and nothing waited for stop where they are. */
static void sl_lib_stop(void) {
    if (atomic_load(&sl_lib_forked))
        return;
    pthread_mutex_lock(&sl_lib_mu);
    int first = !sl_lib_stopped;
    sl_lib_stopped = 1;
    while (sl_lib_calls)
        pthread_cond_wait(&sl_lib_idle, &sl_lib_mu);
    int run = first && sl_lib_started;
    pthread_mutex_unlock(&sl_lib_mu);
    if (run)
        sl_pool_stop();
}
#endif
