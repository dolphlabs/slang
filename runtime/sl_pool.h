/* What sl_pool.c gives the rest of the program: its types, macros and
 * prototypes. Read before sl_pool.c itself, and by every unit of a split --dev
 * build (emit_runtime_file, src/codegen/program.c). */
#ifndef SL_POOL_H
#define SL_POOL_H

SL_API void sl_task_submit(void (*entry)(void *), void *arg);
SL_API void sl_task_submit_copy_to(void (*entry)(void *), const void *src,
    size_t n, int wake, const char *spawn_at);
SL_API void sl_task_submit_copy(void (*entry)(void *), const void *src,
    size_t n, const char *spawn_at);
SL_API void sl_task_submit_copy_joined(void (*entry)(void *), const void *src,
    size_t n);
SL_API int sl_rt_mem_verify_exit(void);
SL_API void sl_rt_verify_wait(long long ns);

/* Fixed-capacity worker array -- generous, not sized to any real
 * machine's core count; sl_pool_start's floor/sysconf logic is what
 * decides how many of these get used. */
#define SL_POOL_MAX_WORKERS 256

/* Plus one for main's own thread (SL_POOL_MAIN_SLOT): the ticker never
 * looks at it (its loop stops at SL_POOL_MAX_WORKERS), but the task
 * dump, the profiler and shutdown read it. */
#define SL_POOL_MAIN_SLOT SL_POOL_MAX_WORKERS

SL_API_INLINE void sl_pool_slot_occupy(long slot, sl_task *t);
SL_API_INLINE void sl_pool_slot_vacate(long slot, sl_task *t);
SL_API void sl_worker_run_loop(long slot_idx);
SL_API void sl_pool_start(void);

#endif
