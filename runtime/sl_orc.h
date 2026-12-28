/* What sl_orc.c gives the rest of the program: its types, macros and
 * prototypes. Read before sl_orc.c itself, and by every unit of a split --dev
 * build (emit_runtime_file, src/codegen/program.c). */
#ifndef SL_ORC_H
#define SL_ORC_H

#ifndef SL_MEM_H
#include "sl_mem.h"
#endif

SL_API void sl_orc_collect(void);
SL_API void sl_orc_forget_root(void *p);
SL_API void sl_orc_register_root(void *p);
SL_API void sl_orc_task_done(void);
SL_API void sl_orc_shutdown_thread(void);

#endif
