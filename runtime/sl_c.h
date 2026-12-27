/* What sl_c.c gives the rest of the program: its types, macros and
 * prototypes. Read before sl_c.c itself, and by every unit of a split --dev
 * build (emit_runtime_file, src/codegen/program.c). */
#ifndef SL_C_H
#define SL_C_H

SL_API const char *sl_c_str(const void *p, long long max);
SL_API void sl_c_free(void *p);
SL_API const char *sl_c_take_str(void *p, long long max);
SL_API sl_bytes *sl_c_bytes(const void *p, long long n, const char *at);
SL_API void *sl_c_alloc(size_t n, const char *at);
SL_API void *sl_c_hold(void *val, const char *type, int is_str);
SL_API void *sl_c_get(void *handle, const char *type, const char *at);
SL_API void sl_c_drop(void *handle, const char *at);

#endif
