/* What sl_fs.c gives the rest of the program: its types, macros and
 * prototypes. Read before sl_fs.c itself, and by every unit of a split --dev
 * build (emit_runtime_file, src/codegen/program.c). */
#ifndef SL_FS_H
#define SL_FS_H

SL_API sl_res_i32_str *sl_fs_open(const char *path);
SL_API sl_res_i32_str *sl_fs_create(const char *path);
SL_API sl_res_bytes_str *sl_fs_read(int fd, int max);
SL_API sl_res_bytes_str *sl_fs_pread(int fd, long long offset, long long len);
SL_API sl_res_i32_str *sl_fs_write(int fd, sl_bytes *data);
SL_API sl_res_bool_str *sl_fs_close(int fd);
SL_API sl_res_bool_str *sl_fs_mkdir(const char *path);
SL_API sl_res_str_str *sl_fs_realpath(const char *path);
SL_API sl_arr *sl_fs_fstat(int fd);

#endif
