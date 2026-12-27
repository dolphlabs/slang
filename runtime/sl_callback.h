/* What sl_callback.c gives the rest of the program: its types, macros and
 * prototypes. Read before sl_callback.c itself, and by every unit of a split --dev
 * build (emit_runtime_file, src/codegen/program.c). */
#ifndef SL_CALLBACK_H
#define SL_CALLBACK_H

SL_API void sl_rt_callback(void (*fn)(void *), void *arg, const char *why);
SL_API char *sl_export_str(const char *s);
SL_API void *sl_export_bytes(const sl_bytes *b, size_t *n);
SL_API __attribute__((noreturn)) void sl_export_die(const char *name,
    char *fail);
SL_API char *sl_rt_export(void (*fn)(void *), void (*fini)(void *), void *arg,
    const char *why);

#endif
