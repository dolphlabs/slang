/* What sl_os.c gives the rest of the program: its types, macros and
 * prototypes. Read before sl_os.c itself, and by every unit of a split --dev
 * build (emit_runtime_file, src/codegen/program.c). */
#ifndef SL_OS_H
#define SL_OS_H

SL_API sl_res_bool_str *sl_os_setenv(const char *k, const char *v);
SL_API sl_res_bool_str *sl_os_unsetenv(const char *k);
SL_API sl_arr *sl_os_environ(void);
SL_API long long sl_os_pid(void);
SL_API sl_res_str_str *sl_os_hostname(void);
SL_API const char *sl_os_tmpdir(void);
SL_API bool sl_os_exists(const char *p);
SL_API bool sl_os_is_dir(const char *p);
SL_API bool sl_os_is_file(const char *p);
SL_API sl_res_int_str *sl_os_size(const char *p);
SL_API sl_res_int_str *sl_os_mtime(const char *p);
SL_API sl_res_int_str *sl_os_mtime_ns(const char *p);
SL_API sl_res__str__str *sl_os_read_dir(const char *p);
SL_API sl_res_bool_str *sl_os_remove(const char *p);
SL_API sl_res_bool_str *sl_os_rename(const char *from, const char *to);
SL_API sl_res_int_str *sl_os_watch(const char *path, sl_arr *excludes);
SL_API sl_res__str__str *sl_os_watch_next(int handle, int64_t deadline);
SL_API sl_res_bool_str *sl_os_watch_close(int handle);

#endif
