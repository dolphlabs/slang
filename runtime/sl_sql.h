/* What sl_sql.c gives the rest of the program: its types, macros and
 * prototypes. Read before sl_sql.c itself, and by every unit of a split --dev
 * build (emit_runtime_file, src/codegen/program.c). */
#ifndef SL_SQL_H
#define SL_SQL_H

SL_API sl_res_rawptr_str *sl_sql_open(const char *path);
SL_API void sl_sql_close(void *db);
SL_API sl_res_int_str *sl_sql_exec(void *dbv, const char *sql);
SL_API long long sl_sql_last_insert_id(void *dbv);
SL_API sl_res_rawptr_str *sl_sql_prepare(void *dbv, const char *sql);
SL_API void sl_sql_finalize(void *st);
SL_API sl_res_bool_str *sl_sql_reset(void *stv);
SL_API sl_res_bool_str *sl_sql_bind_int(void *stv, long long idx, long long v);
SL_API sl_res_bool_str *sl_sql_bind_float(void *stv, long long idx, double v);
SL_API sl_res_bool_str *sl_sql_bind_text(void *stv, long long idx,
    const char *v);
SL_API sl_res_bool_str *sl_sql_bind_blob(void *stv, long long idx, sl_bytes *v);
SL_API sl_res_bool_str *sl_sql_bind_null(void *stv, long long idx);
SL_API sl_res_bool_str *sl_sql_step(void *stv);
SL_API long long sl_sql_col_count(void *stv);
SL_API const char *sl_sql_col_name(void *stv, long long i);
SL_API bool sl_sql_col_is_null(void *stv, long long i);
SL_API long long sl_sql_col_int(void *stv, long long i);
SL_API double sl_sql_col_float(void *stv, long long i);
SL_API const char *sl_sql_col_text(void *stv, long long i);
SL_API sl_bytes *sl_sql_col_blob(void *stv, long long i);

#endif
