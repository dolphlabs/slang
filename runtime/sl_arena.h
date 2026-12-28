/* What sl_arena.c gives the rest of the program: its types, macros and
 * prototypes. Read before sl_arena.c itself, and by every unit of a split --dev
 * build (emit_runtime_file, src/codegen/program.c). */
#ifndef SL_ARENA_H
#define SL_ARENA_H

#ifndef SL_MEM_H
#include "sl_mem.h"
#endif

SL_API void sl_t2_arena_init(sl_t2_arena *a);
SL_API void sl_t2_arena_destroy(sl_t2_arena *a);
SL_API_INLINE sl_t2_arena_mark sl_t2_arena_save(const sl_t2_arena *a);
SL_API void sl_t2_arena_rewind(sl_t2_arena *a, sl_t2_arena_mark m);
SL_API_INLINE void sl_t2_arena_rewind_fast(sl_t2_arena *a, sl_t2_arena_mark m);
SL_API_INLINE void *sl_t2_arena_alloc(sl_t2_arena *a, size_t payload_size,
    uint16_t type_id);
SL_API void sl_t2_arena_scope_push(sl_t2_arena *a);
SL_API void sl_t2_arena_scope_pop(sl_t2_arena *a);

#endif
