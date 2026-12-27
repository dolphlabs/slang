/* What sl_scc.c gives the rest of the program: its types, macros and
 * prototypes. Read before sl_scc.c itself, and by every unit of a split --dev
 * build (emit_runtime_file, src/codegen/program.c). */
#ifndef SL_SCC_H
#define SL_SCC_H

#ifndef SL_MEM_H
#include "sl_mem.h"
#endif

SL_API void sl_scc_suspect(void *p);
SL_API void sl_scc_drain(void);

#endif
