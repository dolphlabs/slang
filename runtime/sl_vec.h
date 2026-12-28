/* What sl_vec.c gives the rest of the program: its types, macros and
 * prototypes. Read before sl_vec.c itself, and by every unit of a split --dev
 * build (emit_runtime_file, src/codegen/program.c). */
#ifndef SL_VEC_H
#define SL_VEC_H

#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

SL_API sl_arr *sl_math_vec_to_f32(sl_arr *a);
SL_API sl_arr *sl_math_vec_to_f64(sl_arr *a);
SL_API sl_arr *sl_math_vec_dequantize(sl_bytes *q, const char *at);
SL_API double sl_math_vec_dot_q(sl_bytes *a, sl_bytes *b, const char *at);

#define SL_VEC_API_DECL(S, T)                                               \
    SL_API_DECL double sl_math_vec_dot_##S(sl_arr *a, sl_arr *b, const char *at); \
    SL_API_DECL double sl_math_vec_sum_##S(sl_arr *a);                        \
    SL_API_DECL double sl_math_vec_norm_##S(sl_arr *a);                       \
    SL_API_DECL double sl_math_vec_distance_##S(sl_arr *a, sl_arr *b, const char *at); \
    SL_API_DECL double sl_math_vec_distance2_##S(sl_arr *a, sl_arr *b, const char *at); \
    SL_API_DECL double sl_math_vec_cosine_##S(sl_arr *a, sl_arr *b, const char *at); \
    SL_API_DECL void sl_math_vec_scale_##S(sl_arr *a, double s);              \
    SL_API_DECL void sl_math_vec_axpy_##S(double alpha, sl_arr *xa, sl_arr *ya, const char *at); \
    SL_API_DECL void sl_math_vec_add_##S(sl_arr *ya, sl_arr *xa, const char *at); \
    SL_API_DECL void sl_math_vec_sub_##S(sl_arr *ya, sl_arr *xa, const char *at); \
    SL_API_DECL void sl_math_vec_mul_##S(sl_arr *ya, sl_arr *xa, const char *at); \
    SL_API_DECL double sl_math_vec_normalize_##S(sl_arr *a);                  \
    SL_API_DECL long long sl_math_vec_argmax_##S(sl_arr *a);                  \
    SL_API_DECL long long sl_math_vec_argmin_##S(sl_arr *a);                  \
    SL_API_DECL sl_arr *sl_math_vec_top_k_##S(sl_arr *a, long long k);        \
    SL_API_DECL sl_arr *sl_math_vec_scores_##S(sl_arr *q, sl_arr *rows, long long dim, const char *at); \
    SL_API_DECL sl_arr *sl_math_vec_top_k_dot_##S(sl_arr *q, sl_arr *rows, long long dim, long long k, const char *at); \
    SL_API_DECL sl_arr *sl_math_vec_top_k_cosine_##S(sl_arr *q, sl_arr *rows, long long dim, long long k, const char *at); \
    SL_API_DECL sl_bytes *sl_math_vec_quantize_##S(sl_arr *a);
SL_VEC_API_DECL(f64, double)
SL_VEC_API_DECL(f32, float)

#endif
