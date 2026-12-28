/* What sl_log.c gives the rest of the program: its types, macros and
 * prototypes. Read before sl_log.c itself, and by every unit of a split --dev
 * build (emit_runtime_file, src/codegen/program.c). */
#ifndef SL_LOG_H
#define SL_LOG_H

SL_API void sl_log_debug(const char *msg);
SL_API void sl_log_info(const char *msg);
SL_API void sl_log_warn(const char *msg);
SL_API void sl_log_error(const char *msg);

#endif
