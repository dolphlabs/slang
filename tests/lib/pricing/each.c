#include <stdint.h>
void each_n(int32_t n, void (*f)(int32_t, void *), void *ctx) {
    for (int32_t i = 0; i < n; i++)
        f(i, ctx);
}
