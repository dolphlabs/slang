#include <stdint.h>
typedef struct { int32_t (*step)(void *, int32_t); void *ctx; int32_t n; } cbg_ops;
int32_t cbg_each(int32_t n, int32_t (*f)(void *, int32_t), void *ctx) {
    int32_t sum = 0;
    for (int32_t i = 0; i < n; i++) sum += f(ctx, i);
    return sum;
}
int32_t cbg_run(const cbg_ops *o) { return cbg_each(o->n, o->step, o->ctx); }
void cbg_free_with(void *p, void (*f)(void *)) { f(p); }
