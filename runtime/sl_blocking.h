/* What sl_blocking.c gives the rest of the program: its types, macros and
 * prototypes. Read before sl_blocking.c itself, and by every unit of a split --dev
 * build (emit_runtime_file, src/codegen/program.c). */
#ifndef SL_BLOCKING_H
#define SL_BLOCKING_H

SL_API void sl_rt_blocking_call(void (*fn)(void *), void *arg);

#endif
