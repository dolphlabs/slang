/* What sl_tritier_compat.c gives the rest of the program: its types, macros and
 * prototypes. Read before sl_tritier_compat.c itself, and by every unit of a split --dev
 * build (emit_runtime_file, src/codegen/program.c). */
#ifndef SL_TRITIER_COMPAT_H
#define SL_TRITIER_COMPAT_H

SL_API void sl_rt_register_thread(void);
SL_API void sl_rt_unregister_thread(void);
SL_API_INLINE sl_t2_arena *sl_task_arena(void);
SL_API void *sl_alloc(size_t n);
SL_API void *sl_alloc_uninit(size_t n);
SL_API void *sl_realloc(void *old, size_t newn);
SL_API void *sl_realloc_buf(void *old, size_t newn);

#endif
