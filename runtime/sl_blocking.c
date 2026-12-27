/* `blocking extern fn` calls. Spliced in only when a program declares one.
 *
 * A plain extern call runs on the worker that made it and cannot be
 * preempted, so a slow one takes that worker away from every other task:
 * eight 300 ms calls on four workers held a 5 ms sleep up for 300 ms. Here
 * the call runs on a thread kept for this, and the task parks until it is
 * done.
 *
 * Threads start as calls need them, up to SLANG_BLOCKING_THREADS (512),
 * and one idle for 10 s ends. Past the limit calls wait their turn. */

#ifndef SL_BLOCKING_H
#include "sl_blocking.h"
#endif

#define SL_BLK_MAX_DEFAULT 512
#define SL_BLK_MAX_LIMIT 4096
#define SL_BLK_IDLE_SECS 10
#define SL_BLK_STACK (1024u * 1024u)

/* On the calling task's stack, as are the arguments `arg` points at. The
 * stack is pinned while a thread can reach them, and the task is parked, so
 * neither moves. */
typedef struct sl_blk_job {
    struct sl_blk_job *next;
    void (*fn)(void *);
    void *arg;
    sl_task *task;
} sl_blk_job;

static pthread_mutex_t sl_blk_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t sl_blk_cv = PTHREAD_COND_INITIALIZER;
/* All below are guarded by sl_blk_mu. */
static sl_blk_job *sl_blk_head;
static sl_blk_job *sl_blk_tail;
static long sl_blk_queued;  /* jobs on the list */
static long sl_blk_idle;    /* threads waiting for one */
static long sl_blk_threads; /* threads alive, or being started */
static long sl_blk_max;     /* 0 until the first call reads the setting */

static void *sl_blk_thread(void *unused) {
    (void)unused;
    /* the call may allocate: a returned str is copied on this thread */
    sl_rt_register_thread();
    pthread_mutex_lock(&sl_blk_mu);
    for (;;) {
        struct timespec until;
        clock_gettime(CLOCK_REALTIME, &until);
        until.tv_sec += SL_BLK_IDLE_SECS;
        int timed_out = 0;
        while (!sl_blk_head && !timed_out) {
            sl_blk_idle++;
            timed_out = pthread_cond_timedwait(&sl_blk_cv, &sl_blk_mu,
                                               &until) == ETIMEDOUT;
            sl_blk_idle--;
        }
        sl_blk_job *j = sl_blk_head;
        if (!j)
            break;
        sl_blk_head = j->next;
        if (!sl_blk_head)
            sl_blk_tail = NULL;
        sl_blk_queued--;
        pthread_mutex_unlock(&sl_blk_mu);
        sl_task *t = j->task;
        j->fn(j->arg);
        /* j is the task's again from here, and gone once it runs */
        atomic_fetch_sub_explicit(&t->stack_pinned, 1, memory_order_acq_rel);
        sl_task_resume(t);
        pthread_mutex_lock(&sl_blk_mu);
    }
    sl_blk_threads--;
    pthread_mutex_unlock(&sl_blk_mu);
    sl_rt_unregister_thread();
    return NULL;
}

/* Runs on the worker's own stack (sl_rt_extern_call): pthread_create needs
 * more than a task's stack is sure to have left. */
static void sl_blk_start_thread(void *ok) {
    pthread_attr_t attr;
    pthread_t th;
    if (pthread_attr_init(&attr) != 0)
        return;
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    pthread_attr_setstacksize(&attr, SL_BLK_STACK);
    *(int *)ok = pthread_create(&th, &attr, sl_blk_thread, NULL) == 0;
    pthread_attr_destroy(&attr);
}

static long sl_blk_read_max(void) {
    char *env = sl_env_copy("SLANG_BLOCKING_THREADS");
    long v = env ? strtol(env, NULL, 10) : 0;
    free(env);
    if (v < 1)
        return SL_BLK_MAX_DEFAULT;
    return v > SL_BLK_MAX_LIMIT ? SL_BLK_MAX_LIMIT : v;
}

SL_API void sl_rt_blocking_call(void (*fn)(void *), void *arg) {
    sl_rt_preempt_disable();
    sl_task *t = sl_rt_cur();
    if (!t || !t->stack_base || !sl_rt_on_task_stack(t)) {
        /* nothing here can park */
        fn(arg);
        sl_rt_preempt_enable();
        return;
    }
    pthread_mutex_lock(&sl_blk_mu);
    if (!sl_blk_max)
        sl_blk_max = sl_blk_read_max();
    if (sl_blk_idle <= sl_blk_queued && sl_blk_threads < sl_blk_max) {
        int ok = 0;
        sl_blk_threads++;
        pthread_mutex_unlock(&sl_blk_mu);
        sl_rt_extern_call(sl_blk_start_thread, &ok);
        pthread_mutex_lock(&sl_blk_mu);
        if (!ok)
            sl_blk_threads--;
    }
    if (!sl_blk_threads) {
        /* the system will give us no thread: a slow call beats none */
        pthread_mutex_unlock(&sl_blk_mu);
        sl_rt_extern_call(fn, arg);
        sl_rt_preempt_enable();
        return;
    }
    sl_blk_job job = {NULL, fn, arg, t};
    if (sl_blk_tail)
        sl_blk_tail->next = &job;
    else
        sl_blk_head = &job;
    sl_blk_tail = &job;
    sl_blk_queued++;
    atomic_fetch_add_explicit(&t->stack_pinned, 1, memory_order_acq_rel);
    pthread_cond_signal(&sl_blk_cv);
    sl_task_set_wait(t, "blocking call");
    /* sl_blk_mu is released once this task is off its stack, so no thread
       takes the job before then (sl_task_park) */
    sl_task_park(&sl_blk_mu);
    sl_rt_preempt_enable();
}
