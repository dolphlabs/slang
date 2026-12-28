/* math: the functions that allocate. The rest are inline, in sl_math.h. */

#ifndef SL_MATH_H
#include "sl_math.h"
#endif

/* ---- formatting: the functions here that allocate ---- */

static inline char *sl_math_format_with(const char *fmt, int prec, double x) {
    sl_rt_preempt_disable();
    int n = snprintf(NULL, 0, fmt, prec, x);
    char small[64];
    char *buf = n < (int)sizeof small ? small : (char *)malloc((size_t)n + 1);
    snprintf(buf, (size_t)n + 1, fmt, prec, x);
    sl_rt_preempt_enable();
    char *s = sl_strdup(buf);
    if (buf != small)
        free(buf);
    return s;
}

/* `digits` significant digits (1..17), %g's style */
SL_API_INLINE char *sl_math_format(double x, long long digits) {
    int d = digits < 1 ? 1 : digits > 17 ? 17 : (int)digits;
    return sl_math_format_with("%.*g", d, x);
}

/* `decimals` places after the point (0..100), never an exponent */
SL_API_INLINE char *sl_math_format_fixed(double x, long long decimals) {
    int d = decimals < 0 ? 0 : decimals > 100 ? 100 : (int)decimals;
    return sl_math_format_with("%.*f", d, x);
}

/* scientific, `digits` after the point (0..40): 1.25e+03 */
SL_API_INLINE char *sl_math_format_sci(double x, long long digits) {
    int d = digits < 0 ? 0 : digits > 40 ? 40 : (int)digits;
    return sl_math_format_with("%.*e", d, x);
}
