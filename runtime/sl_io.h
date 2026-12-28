/* What sl_io.c gives the rest of the program: its types, macros and
 * prototypes. Read before sl_io.c itself, and by every unit of a split --dev
 * build (emit_runtime_file, src/codegen/program.c). */
#ifndef SL_IO_H
#define SL_IO_H

SL_API sl_res_opt_str__str *sl_io_read_line(void);
SL_API sl_res_bytes_str *sl_io_read_all(void);
SL_API void sl_io_eprint(const char *s);
SL_API void sl_io_eprintln(const char *s);
SL_API void sl_io_flush(void);
SL_API bool sl_io_is_tty(int32_t fd);
SL_API sl_res_bool_str *sl_io_raw_on(void);
SL_API sl_res_bool_str *sl_io_raw_off(void);
SL_API sl_res_opt_str__str *sl_io_read_secret(void);
SL_API sl_opt_int *sl_io_term_width(void);
SL_API sl_opt_int *sl_io_term_height(void);
SL_API sl_res_opt_str__str *sl_io_read_key(void);

#endif
