#ifndef SL_MEM_H
#define SL_MEM_H

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

/* Slang Scope-Owned (Tri-Tier) Memory Model ABI.
 *
 * Tier 1: Stack & implicit borrow (const T*, auto-move on last use).
 * Tier 2: Per-task / per-request bump arena (O(1) rewind, no locks).
 * Tier 3: Task-isolated owned heap with deterministic reference counting:
 *         - 8-byte header immediately preceding every Tier 3 payload.
 *         - Non-atomic RC by default (1 cycle); atomic RC only when
 *           SL_HDR_SHARED is set (channel alias / spawn capture / mutex).
 *         - Static type-graph acyclicity: only types in a cycle SCC get
 *           SL_HDR_CYCLIC and participate in per-task ORC trial deletion.
 */

/* How the runtime's functions are declared: static in a program that is one C
 * file, extern in the units of a split --dev build, which define these. */
#ifndef SL_API
#define SL_API static
#endif
#ifndef SL_API_DECL
#define SL_API_DECL static
#endif
#ifndef SL_API_INLINE
#define SL_API_INLINE static inline
#endif
#ifndef SL_API_ALWAYS_INLINE
#define SL_API_ALWAYS_INLINE __attribute__((always_inline)) static inline
#endif

#include <stddef.h>
#include <stdint.h>

/* ---- Tier 3 object header (8 bytes, 8-byte aligned before payload) ---- */
typedef struct sl_hdr {
    uint32_t rc;        /* Reference count: 1 = unique owner, 0 = freed */
    uint16_t type_id;   /* Index into generated sl_type_table[] (0 = raw/leaf) */
    uint8_t  flags;     /* SL_HDR_* bitmask */
    uint8_t  color;     /* ORC trial-deletion color (used iff SL_HDR_CYCLIC) */
} sl_hdr;

_Static_assert(sizeof(sl_hdr) == 8, "sl_hdr must be exactly 8 bytes");

/* Built-in Tier 3 type IDs (user structs start at SL_TID_USER_BASE). */
#define SL_TID_RAW       0u
#define SL_TID_ARR       1u
#define SL_TID_MAP       2u
#define SL_TID_BYTES     3u
#define SL_TID_CHAN      4u
#define SL_TID_MUTEX     5u
#define SL_TID_JOIN      6u
#define SL_TID_USER_BASE 7u

/* Header flag bits */
#define SL_HDR_SHARED     (1u << 0) /* Multi-thread visible: use atomic RC */
#define SL_HDR_CYCLIC     (1u << 1) /* Type is in a recursive cycle SCC */
#define SL_HDR_ARENA      (1u << 2) /* Tier 2 arena-backed (not freed via RC) */
#define SL_HDR_IMMUTABLE  (1u << 3) /* Read-only / frozen */
#define SL_HDR_IN_ROOTS   (1u << 4) /* Buffered in per-task ORC root list */
#define SL_HDR_TRACED     (1u << 5) /* Can be in a cycle once shared: a CYCLIC
                                       type, or one that leads back to itself
                                       through a channel or a join */

/* The count of an object that is SHARED and TRACED keeps the top bits for
 * the collector of shared cycles (shared-cycles-design.md). A release clears
 * the mark in the same atomic step that lowers the count, so a mark still
 * set means no reference was dropped since the collector set it. Every
 * other object's count is a plain number. */
#define SL_RC_MARK     (1u << 31)
#define SL_RC_BUFFERED (1u << 30) /* on a suspect list, which keeps its block */
#define SL_RC_DONE     (1u << 29) /* destroyed; the block waits for that list */
#define SL_RC_COUNT    ((1u << 29) - 1u)

/* ORC colors (Bacon-Rajan trial deletion, used only when SL_HDR_CYCLIC) */
#define SL_ORC_BLACK  0u /* In use or free */
#define SL_ORC_PURPLE 1u /* Possible root of a garbage cycle */
#define SL_ORC_GRAY   2u /* Possible member of a garbage cycle */
#define SL_ORC_WHITE  3u /* Confirmed garbage cycle member */

/* Per-type callbacks registered in generated sl_type_table[].
 * - drop(obj):  release all child Tier 3 pointers owned by `obj` (do NOT free `obj` itself).
 * - share(obj): recursively mark all child Tier 3 pointers as SL_HDR_SHARED.
 * - visit(obj, fn, ctx): visit child Tier 3 pointers (only needed for SL_HDR_CYCLIC types). */
typedef void (*sl_drop_fn)(void *obj);
typedef void (*sl_share_fn)(void *obj);
typedef void (*sl_visit_fn)(void *obj, void (*cb)(void *child, void *ctx), void *ctx);

typedef struct sl_type_desc {
    sl_drop_fn  drop;
    sl_share_fn share;
    sl_visit_fn visit;
    uint32_t    size;   /* Payload size in bytes (0 = variable-sized) */
    uint8_t     flags;  /* Default header flags (e.g. SL_HDR_CYCLIC) */
    const char *name;   /* Diagnostic type name */
} sl_type_desc;

/* Container slots holding an RC value (opt[T], result[T, E], a value
 * struct with RC fields) rather than one RC pointer. A list, map, channel
 * or join built with an element kind of SL_ELEM_VAL + i reaches its
 * elements through entry i of the generated sl_elem_ops table
 * (sl_rc_register_elem_ops): each function takes the slot's address. */
typedef void (*sl_elem_fn)(void *slot);

typedef struct sl_elem_ops {
    sl_elem_fn drop;   /* release what the slot holds */
    sl_elem_fn share;  /* promote what it holds to shared counts */
    sl_elem_fn retain; /* take another reference to what it holds */
    /* hand every RC pointer it holds to cb (the cycle collector) */
    void (*visit)(void *slot, void (*cb)(void *child, void *ctx), void *ctx);
    uint32_t   size;   /* sizeof the slot, checked against the container's */
    uint32_t   hdr_flags; /* SL_HDR_CYCLIC, SL_HDR_TRACED: what a list or
                             map of these is made with */
    const char *name;  /* the slang type, for diagnostics */
} sl_elem_ops;

#define SL_ELEM_VAL 16

/* Verification counters enabled under --mem-verify / SL_MEM_VERIFY. */
typedef struct sl_mem_stats {
    uint64_t tier3_allocs;
    uint64_t tier3_frees;
    uint64_t tier3_bytes_alloc;
    uint64_t tier3_bytes_freed;
    uint64_t share_promotions;
    uint64_t arena_allocs;
    uint64_t arena_rewinds;
    uint64_t arena_bytes_peak;
} sl_mem_stats;

/* Tier 2 bump-pointer arena public structs (defined here so --dev split
 * headers see them without duplicating sl_arena.c). */
typedef struct sl_t2_arena_slab  sl_t2_arena_slab;
typedef struct sl_t2_arena_spill sl_t2_arena_spill;
typedef struct sl_t2_arena_scope sl_t2_arena_scope;

typedef struct sl_t2_arena {
    sl_t2_arena_slab  *cur;
    sl_t2_arena_slab  *reserve;
    sl_t2_arena_spill *spills;
    sl_t2_arena_scope *scopes;
    size_t             bytes_live;
    size_t             bytes_peak;
} sl_t2_arena;

typedef struct sl_t2_arena_mark {
    sl_t2_arena_slab  *slab;
    size_t             used;
    sl_t2_arena_spill *spill;
    size_t             bytes_live;
} sl_t2_arena_mark;

#endif /* SL_MEM_H */
