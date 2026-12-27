/* What sl_time.c gives the rest of the program: its types, macros and
 * prototypes. Read before sl_time.c itself, and by every unit of a split --dev
 * build (emit_runtime_file, src/codegen/program.c). */
#ifndef SL_TIME_H
#define SL_TIME_H

SL_API long long sl_time_mono(void);
SL_API long long sl_time_wall(void);
SL_API long long sl_time_put_http_date(sl_wire w, long long off);
SL_API char *sl_time_http_date(void);
SL_API void sl_time_start(void);
SL_API void sl_time_sleep(long long ns);

#endif
