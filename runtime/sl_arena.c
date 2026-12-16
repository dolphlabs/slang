/* Slang Tier 2 Runtime: Per-Task / Per-Request Bump-Pointer Arena.
 *
 * - Fast path: 16-byte aligned bump-pointer add (~2 ns, zero locks).
 * - Every arena object carries a 16-byte sl_rc_prefix with SL_HDR_ARENA set,
 *   so sl_retain() / sl_release() are instant no-ops if a generic function
 *   receives an arena-backed pointer.
 * - O(1) nested checkpoints via sl_arena_mark() / sl_arena_rewind() for
 *   HTTP request boundaries, actor commands, and loop iterations.
 * - Oversized allocations (> SL_ARENA_SPILL_THRESH) go to a per-scope spill
 *   list that is freed on rewind so one large payload never bloats the slab.
 */

#include "sl_mem.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef SL_API
#define SL_API static
#endif
#ifndef SL_API_INLINE
#define SL_API_INLINE static inline
#endif

#define SL_ARENA_SLAB_SIZE    (64u * 1024u)
#define SL_ARENA_SPILL_THRESH (32u * 1024u)

typedef struct sl_arena_slab {
    struct sl_arena_slab *prev;
    size_t cap;
    size_t used;
    /* 16-byte aligned payload follows */
    uint8_t data[] __attribute__((aligned(16)));
} sl_arena_slab;

typedef struct sl_arena_spill {
    struct sl_arena_spill *prev;
    size_t bytes;
    uint8_t data[] __attribute__((aligned(16)));
} sl_arena_spill;

typedef struct sl_arena {
    sl_arena_slab  *cur;
    sl_arena_slab  *reserve; /* One cached slab kept across rewinds */
    sl_arena_spill *spills;
    size_t          bytes_live;
    size_t          bytes_peak;
} sl_arena;

typedef struct sl_arena_mark {
    sl_arena_slab  *slab;
    size_t          used;
    sl_arena_spill *spill;
    size_t          bytes_live;
} sl_arena_mark;

static sl_arena_slab *sl_arena_new_slab(size_t cap) {
    sl_arena_slab *s = (sl_arena_slab *)malloc(sizeof(sl_arena_slab) + cap);
    if (!s) {
        fprintf(stderr, "slang: out of memory (arena slab %zu bytes)\n", cap);
        abort();
    }
    s->prev = NULL;
    s->cap = cap;
    s->used = 0;
    return s;
}

SL_API void sl_arena_init(sl_arena *a) {
    memset(a, 0, sizeof(*a));
}

SL_API void sl_arena_destroy(sl_arena *a) {
    sl_arena_slab *s = a->cur;
    while (s) {
        sl_arena_slab *prev = s->prev;
        free(s);
        s = prev;
    }
    if (a->reserve) {
        free(a->reserve);
    }
    sl_arena_spill *sp = a->spills;
    while (sp) {
        sl_arena_spill *prev = sp->prev;
        free(sp);
        sp = prev;
    }
    memset(a, 0, sizeof(*a));
}

SL_API_INLINE sl_arena_mark sl_arena_save(const sl_arena *a) {
    sl_arena_mark m;
    m.slab = a->cur;
    m.used = a->cur ? a->cur->used : 0;
    m.spill = a->spills;
    m.bytes_live = a->bytes_live;
    return m;
}

SL_API void sl_arena_rewind(sl_arena *a, sl_arena_mark m) {
    /* Free any oversized spills allocated after the mark. */
    while (a->spills != m.spill) {
        sl_arena_spill *prev = a->spills->prev;
        free(a->spills);
        a->spills = prev;
    }
    /* Unwind any slabs allocated after the mark, keeping at most 1 in reserve
     * so repeated loop/request rewinds never hit malloc/free. */
    while (a->cur != m.slab) {
        sl_arena_slab *s = a->cur;
        a->cur = s->prev;
        if (!a->reserve && s->cap == SL_ARENA_SLAB_SIZE) {
            s->prev = NULL;
            s->used = 0;
            a->reserve = s;
        } else {
            free(s);
        }
    }
    if (a->cur) {
        a->cur->used = m.used;
    }
    a->bytes_live = m.bytes_live;
#ifdef SL_MEM_VERIFY
    __atomic_fetch_add(&sl_rc_stats.arena_rewinds, 1, __ATOMIC_RELAXED);
#endif
}

static void *sl_arena_alloc_slow(sl_arena *a, size_t payload_size, uint16_t type_id) {
    size_t aligned = (16u + payload_size + 15u) & ~(size_t)15u;
    if (payload_size > SL_ARENA_SPILL_THRESH) {
        sl_arena_spill *sp = (sl_arena_spill *)malloc(sizeof(sl_arena_spill) + aligned);
        if (!sp) {
            fprintf(stderr, "slang: out of memory (arena spill %zu bytes)\n", payload_size);
            abort();
        }
        sp->prev = a->spills;
        sp->bytes = aligned;
        a->spills = sp;
        a->bytes_live += aligned;
        if (a->bytes_live > a->bytes_peak) a->bytes_peak = a->bytes_live;
        sl_rc_prefix *pre = (sl_rc_prefix *)sp->data;
        pre->total_size = (uint64_t)aligned;
        pre->hdr.rc = 1;
        pre->hdr.type_id = type_id;
        pre->hdr.flags = SL_HDR_ARENA;
        pre->hdr.color = SL_ORC_BLACK;
        void *payload = (void *)(pre + 1);
        if (payload_size > 0) memset(payload, 0, payload_size);
        return payload;
    }

    sl_arena_slab *ns = NULL;
    if (a->reserve && a->reserve->cap >= aligned) {
        ns = a->reserve;
        a->reserve = NULL;
        ns->used = 0;
    } else {
        size_t cap = aligned > SL_ARENA_SLAB_SIZE ? aligned : SL_ARENA_SLAB_SIZE;
        ns = sl_arena_new_slab(cap);
    }
    ns->prev = a->cur;
    a->cur = ns;

    sl_rc_prefix *pre = (sl_rc_prefix *)(ns->data + ns->used);
    ns->used += aligned;
    a->bytes_live += aligned;
    if (a->bytes_live > a->bytes_peak) a->bytes_peak = a->bytes_live;
    pre->total_size = (uint64_t)aligned;
    pre->hdr.rc = 1;
    pre->hdr.type_id = type_id;
    pre->hdr.flags = SL_HDR_ARENA;
    pre->hdr.color = SL_ORC_BLACK;
    void *payload = (void *)(pre + 1);
    if (payload_size > 0) memset(payload, 0, payload_size);
    return payload;
}

SL_API_INLINE void *sl_arena_alloc(sl_arena *a, size_t payload_size, uint16_t type_id) {
#ifdef SL_MEM_VERIFY
    __atomic_fetch_add(&sl_rc_stats.arena_allocs, 1, __ATOMIC_RELAXED);
#endif
    size_t aligned = (16u + payload_size + 15u) & ~(size_t)15u;
    sl_arena_slab *s = a->cur;
    if (__builtin_expect(s != NULL && payload_size <= SL_ARENA_SPILL_THRESH &&
                         s->used + aligned <= s->cap, 1)) {
        sl_rc_prefix *pre = (sl_rc_prefix *)(s->data + s->used);
        s->used += aligned;
        a->bytes_live += aligned;
        if (a->bytes_live > a->bytes_peak) a->bytes_peak = a->bytes_live;
        pre->total_size = (uint64_t)aligned;
        pre->hdr.rc = 1;
        pre->hdr.type_id = type_id;
        pre->hdr.flags = SL_HDR_ARENA;
        pre->hdr.color = SL_ORC_BLACK;
        void *payload = (void *)(pre + 1);
        if (payload_size > 0) memset(payload, 0, payload_size);
        return payload;
    }
    return sl_arena_alloc_slow(a, payload_size, type_id);
}
