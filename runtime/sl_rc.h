/* What sl_rc.c gives the rest of the program: its types, macros and
 * prototypes. Read before sl_rc.c itself, and by every unit of a split --dev
 * build (emit_runtime_file, src/codegen/program.c). */
#ifndef SL_RC_H
#define SL_RC_H

#ifndef SL_MEM_H
#include "sl_mem.h"
#endif

SL_API void sl_rc_register_types(const sl_type_desc *table, uint16_t count);
SL_API void sl_rc_register_elem_ops(const sl_elem_ops *table, uint32_t count);
SL_API_INLINE int sl_rc_page_has(const void *p);
SL_API void sl_rc_flush_tcache(void);
SL_API sl_mem_stats sl_mem_stats_get(void);
SL_API void sl_mem_stats_reset(void);
SL_API int sl_mem_verify_check(void);
SL_API_INLINE void *sl_rc_alloc_raw(size_t payload_size, uint16_t type_id,
    uint8_t flags, int zero);
SL_API_INLINE void *sl_rc_alloc(size_t payload_size, uint16_t type_id,
    uint8_t flags);
SL_API_INLINE void *sl_rc_alloc_uninit(size_t payload_size, uint16_t type_id,
    uint8_t flags);
SL_API void sl_orc_register_root(void *p);
SL_API void sl_orc_forget_root(void *p);
SL_API void sl_rc_destroy(void *p);
SL_API void sl_rc_set_empty_bytes(const void *p);
SL_API_INLINE void sl_retain(void *p);
SL_API void sl_scc_suspect(void *p);
SL_API void *sl_guard_enter(const void *addr);
SL_API void sl_guard_leave(void *guard);
SL_API_INLINE void sl_release(void *p);
SL_API_INLINE int sl_is_unique(void *p);
SL_API void sl_mark_shared_deep(void *p);
SL_API_INLINE void sl_share_if_parent_shared(const void *parent, void *child);
SL_API_INLINE int sl_str_has_magic(const void *s);
SL_API_INLINE int sl_str_is_rc(const void *s);
SL_API_INLINE void sl_retain_str(const void *s);
SL_API_INLINE void sl_release_str(const void *s);
SL_API_INLINE void sl_mark_shared_str(const void *s);
SL_API_INLINE void sl_share_str_if_parent_shared(const void *parent,
    const void *child);

#endif
