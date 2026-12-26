/* C that calls back: during the call, from its own thread, through a
 * struct field, and nested. */
#define _POSIX_C_SOURCE 200809L
#include <pthread.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

typedef struct { double x, y; } cb_pt;
typedef struct { int32_t (*step)(void *, int32_t); void *ctx; int32_t n; } cb_ops;

int32_t cb_each(int32_t n, int32_t (*f)(void *, int32_t), void *ctx) {
    int32_t sum = 0;
    for (int32_t i = 0; i < n; i++) sum += f(ctx, i);
    return sum;
}
int32_t cb_ops_run(const cb_ops *o) {
    return o->step ? cb_each(o->n, o->step, o->ctx) : -1;
}
double cb_map(cb_pt p, cb_pt (*f)(cb_pt, float, uint8_t), int32_t n) {
    for (int32_t i = 0; i < n; i++) p = f(p, 1.5f, 200);
    return p.x + p.y;
}
void cb_names(void (*f)(void *, const char *), void *ctx) {
    char buf[16];
    for (int i = 0; i < 3; i++) {
        strcpy(buf, "name-0");
        buf[5] = (char)('0' + i);
        f(ctx, buf);
        memset(buf, 'x', sizeof buf - 1);
    }
    f(ctx, NULL);
}

typedef struct { int32_t (*f)(void *, int32_t); void *ctx; int32_t n, sum; } cb_thr;
static void *cb_thr_main(void *p) {
    cb_thr *t = p;
    t->sum = cb_each(t->n, t->f, t->ctx);
    return NULL;
}
/* on k threads of its own; waits for them */
int32_t cb_threads(int32_t k, int32_t n, int32_t (*f)(void *, int32_t), void *ctx) {
    pthread_t th[16];
    cb_thr t[16];
    int32_t sum = 0;
    for (int32_t i = 0; i < k; i++) {
        t[i] = (cb_thr){f, ctx, n, 0};
        pthread_create(&th[i], NULL, cb_thr_main, &t[i]);
    }
    for (int32_t i = 0; i < k; i++) {
        pthread_join(th[i], NULL);
        sum += t[i].sum;
    }
    return sum;
}
static int cb_cmp_calls;
int32_t cb_sort(int64_t *v, int32_t n, int32_t (*cmp)(const void *, const void *)) {
    cb_cmp_calls = 0;
    qsort(v, (size_t)n, sizeof *v, (int (*)(const void *, const void *))cmp);
    return n;
}
