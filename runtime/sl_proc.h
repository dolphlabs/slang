/* What sl_proc.c gives the rest of the program: its types, macros and
 * prototypes. Read before sl_proc.c itself, and by every unit of a split --dev
 * build (emit_runtime_file, src/codegen/program.c). */
#ifndef SL_PROC_H
#define SL_PROC_H

SL_API void sl_proc_install_signal_handlers(void);
SL_API bool sl_proc_shutdown_requested(void);
SL_API long long sl_proc_active_tasks(void);
SL_API void sl_proc_wait_idle(void);
SL_API bool sl_proc_wait_idle_until(sl_until u);
SL_API_DECL int sl_proc_argc;
SL_API_DECL char **sl_proc_argv;
SL_API sl_arr *sl_proc_args(void);
SL_API sl_res_str_str *sl_proc_cwd(void);
SL_API sl_opt_str *sl_proc_getenv(const char *name);
SL_API sl_res_int_str *sl_proc_spawn(sl_arr *argv_arr, sl_arr *env_arr,
    const char *dir, int flags);
SL_API sl_res_int_str *sl_proc_spawn_fds(sl_arr *argv_arr, sl_arr *env_arr,
    const char *dir, int flags, sl_arr *fds_arr);
SL_API sl_arr *sl_proc_runtime_stats(void);
SL_API void sl_proc_arena_reset(void);
SL_API void sl_proc_arena_scope_enter(void);
SL_API void sl_proc_arena_scope_exit(void);
SL_API long long sl_proc_arena_live_bytes(void);
SL_API long long sl_proc_arena_peak_bytes(void);
SL_API char *sl_proc_task_dump(void);
SL_API char *sl_proc_cpu_profile(long long duration_ms);
SL_API char *sl_proc_heap_profile(void);
SL_API sl_res_bool_str *sl_proc_kill(long long pid, int sig);
SL_API sl_res_int_str *sl_proc_wait(long long pid_val, sl_until deadline);

#endif
