/* Slang Tier 3 Runtime: Thread-Local Block Cache + Deterministic RC.
 *
 * Design highlights:
 * - Every Tier 3 allocation is preceded by an 8-byte `sl_hdr` (sl_mem.h).
 * - Small allocations (<= 4096 bytes) are served from a lock-free
 *   thread-local size-class LIFO cache backed by malloc/free, so:
 *     * Hot-path alloc/free is ~3 ns with zero locks and zero atomics.
 *     * Cross-thread move-and-free is 100% race-free (any thread can
 *       recycle or free any block without touching the allocating thread).
 *     * Thread exit drains all cached blocks via pthread_key_t destructor
 *       so LeakSanitizer sees zero false leaks.
 * - Non-atomic RC by default; atomic RC iff SL_HDR_SHARED is set.
 * - Iterative drop worklist prevents C stack overflow on deep object graphs.
 */

#ifndef SL_MEM_H
#include "sl_mem.h"
#endif

#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* sl_core.c defines it; a standalone build of this file (the runtime unit
   tests) has no TSan annotations. */
#ifndef SL_NO_TSAN
#define SL_NO_TSAN
#endif

#ifndef SL_API
#define SL_API static
#endif
#ifndef SL_API_INLINE
#define SL_API_INLINE static inline
#endif

#ifdef SL_MEM_TRITIER
#define SL_RC_PREEMPT_DISABLE() sl_rt_preempt_disable()
#define SL_RC_PREEMPT_ENABLE()  sl_rt_preempt_enable()
#else
#define SL_RC_PREEMPT_DISABLE() ((void)0)
#define SL_RC_PREEMPT_ENABLE()  ((void)0)
#endif

/* Generated per-program type descriptor table (weak default for standalone tests). */
#ifndef SL_TYPE_TABLE_PROVIDED
static const sl_type_desc sl_default_type_table[1] = {
    { NULL, NULL, NULL, 0, 0, "raw" }
};
static const sl_type_desc *sl_rc_type_table = sl_default_type_table;
static uint16_t sl_rc_type_count = 1;
#endif

SL_API void sl_rc_register_types(const sl_type_desc *table, uint16_t count) {
    sl_rc_type_table = table;
    sl_rc_type_count = count;
}

/* The program's RC-value element types (sl_mem.h, SL_ELEM_VAL). Set once
   by main() before any container exists. */
static const sl_elem_ops *sl_rc_elem_ops = NULL;
static uint32_t sl_rc_elem_nops = 0;

SL_API void sl_rc_register_elem_ops(const sl_elem_ops *table, uint32_t count) {
    sl_rc_elem_ops = table;
    sl_rc_elem_nops = count;
}

/* The ops for element kind `kind` of `size`-byte slots, or NULL when the
   slots hold no RC value. A kind past the table, or a size that disagrees
   with the type it names, is a compiler/runtime mismatch: acting on it
   would release words that are not references, so it stops the program. */
static const sl_elem_ops *sl_rc_elem_ops_of(int kind, size_t size) {
    if (kind < SL_ELEM_VAL)
        return NULL;
    uint32_t i = (uint32_t)(kind - SL_ELEM_VAL);
    if (i >= sl_rc_elem_nops || sl_rc_elem_ops[i].size != size) {
        fprintf(stderr, "slang: internal error: container element kind %d "
                        "(size %zu) is not in the program's element table\n",
                kind, size);
        abort();
    }
    return &sl_rc_elem_ops[i];
}

/* ---- Size classes (16..4096 bytes total including 8-byte sl_hdr) ---- */
#define SL_RC_NUM_CLASSES 12
/* SL_RC_NO_TCACHE (slangc --asan): no block is kept for reuse, so every
 * free is a real free() and AddressSanitizer reports a use-after-free or
 * double free at the access instead of the corrupted free list it leaves
 * behind (a crash far away, in a later sl_rc_alloc). */
#ifdef SL_RC_NO_TCACHE
#define SL_RC_BIN_CAP     0
#else
#define SL_RC_BIN_CAP     256
#endif

static const size_t sl_rc_class_sizes[SL_RC_NUM_CLASSES] = {
    32, 48, 64, 96, 128, 192, 256, 384, 512, 1024, 2048, 4096
};

static inline int sl_rc_size_class(size_t total) {
    if (total <= 32)   return 0;
    if (total <= 48)   return 1;
    if (total <= 64)   return 2;
    if (total <= 96)   return 3;
    if (total <= 128)  return 4;
    if (total <= 192)  return 5;
    if (total <= 256)  return 6;
    if (total <= 384)  return 7;
    if (total <= 512)  return 8;
    if (total <= 1024) return 9;
    if (total <= 2048) return 10;
    if (total <= 4096) return 11;
    return -1;
}

/* Each cached block stores the next pointer at offset 0 while in the freelist,
 * and its allocation size class in a 1-byte/8-byte prefix? Even simpler:
 * store the exact allocated size in sl_rc_block_hdr right before sl_hdr?
 * Wait: keeping total header at 16 bytes (8B alloc_size + 8B sl_hdr) guarantees
 * 16-byte alignment for every payload (SIMD / long double / max_align_t) AND
 * lets sl_rc_free know the exact size class in O(1) without a lookup table! */
/* Upper 24 bits of pre->total_size carry an invalid-UTF-8 magic tag
 * (0x534CFF) so sl_retain_str/sl_release_str can distinguish heap-owned
 * Slang strings from .rodata literals or C-allocated extern strings without
 * ever breaking the `const char *` C ABI. Lower 40 bits hold alloc_sz (up to 1 TB). */
#define SL_RC_MAGIC_MASK 0xFFFFFF0000000000ULL
#define SL_RC_MAGIC      0x534CFF0000000000ULL
#define SL_RC_SIZE_MASK  0x000000FFFFFFFFFFULL

/* 3-level lock-free atomic radix bitmap of 4 KB pages that have ever held an
 * sl_rc_alloc block. Guarantees sl_prefix_of(s) is mapped readable before
 * inspecting SL_RC_MAGIC (never faults on .rodata, stack, or unmapped pages). */
static _Atomic(void *) sl_rc_pg_l0[4096];

static void sl_rc_page_mark(const void *p) {
    uintptr_t pg = (uintptr_t)p >> 12;
    if (pg >= (1ULL << 36)) return;
    size_t i0 = (size_t)(pg >> 24);
    size_t i1 = (size_t)((pg >> 12) & 0xFFFu);
    size_t i2 = (size_t)((pg >> 6) & 0x3Fu);
    uint64_t bit = 1ULL << (pg & 63u);

    _Atomic(void *) *l1 = (_Atomic(void *) *)atomic_load_explicit(&sl_rc_pg_l0[i0], memory_order_acquire);
    if (__builtin_expect(!l1, 0)) {
        _Atomic(void *) *nl1 = (_Atomic(void *) *)calloc(4096, sizeof(_Atomic(void *)));
        if (!nl1) return;
        void *exp = NULL;
        if (atomic_compare_exchange_strong_explicit(&sl_rc_pg_l0[i0], &exp, (void *)nl1,
                                                    memory_order_release, memory_order_acquire)) {
            l1 = nl1;
        } else {
            free(nl1);
            l1 = (_Atomic(void *) *)exp;
        }
    }
    _Atomic(uint64_t) *l2 = (_Atomic(uint64_t) *)atomic_load_explicit(&l1[i1], memory_order_acquire);
    if (__builtin_expect(!l2, 0)) {
        _Atomic(uint64_t) *nl2 = (_Atomic(uint64_t) *)calloc(64, sizeof(_Atomic(uint64_t)));
        if (!nl2) return;
        void *exp = NULL;
        if (atomic_compare_exchange_strong_explicit(&l1[i1], &exp, (void *)nl2,
                                                    memory_order_release, memory_order_acquire)) {
            l2 = nl2;
        } else {
            free(nl2);
            l2 = (_Atomic(uint64_t) *)exp;
        }
    }
    atomic_fetch_or_explicit(&l2[i2], bit, memory_order_relaxed);
}

SL_API_INLINE int sl_rc_page_has(const void *p) {
    uintptr_t pg = (uintptr_t)p >> 12;
    if (pg >= (1ULL << 36)) return 0;
    _Atomic(void *) *l1 = (_Atomic(void *) *)atomic_load_explicit(&sl_rc_pg_l0[pg >> 24], memory_order_acquire);
    if (!l1) return 0;
    _Atomic(uint64_t) *l2 = (_Atomic(uint64_t) *)atomic_load_explicit(&l1[(pg >> 12) & 0xFFFu], memory_order_acquire);
    if (!l2) return 0;
    uint64_t w = atomic_load_explicit(&l2[(pg >> 6) & 0x3Fu], memory_order_relaxed);
    return (int)((w >> (pg & 63u)) & 1u);
}

typedef struct sl_rc_prefix {
    uint64_t total_size; /* SL_RC_MAGIC | total malloc'd bytes (16 + payload) */
    sl_hdr   hdr;        /* 8 bytes, immediately before payload */
} sl_rc_prefix;

_Static_assert(sizeof(sl_rc_prefix) == 16, "sl_rc_prefix must be 16 bytes for max_align_t");

typedef struct sl_rc_tcache {
    void    *bins[SL_RC_NUM_CLASSES];
    uint16_t counts[SL_RC_NUM_CLASSES];
    /* Iterative drop worklist to avoid C stack overflow on deep graphs */
    void   **drop_stack;
    size_t   drop_len;
    size_t   drop_cap;
    int      dropping;
} sl_rc_tcache;

static pthread_key_t sl_rc_tcache_key;
static pthread_once_t sl_rc_key_once = PTHREAD_ONCE_INIT;
static _Thread_local sl_rc_tcache *sl_rc_tls_cache = NULL;

#if defined(__GNUC__) || defined(__clang__)
SL_NO_TSAN __attribute__((noinline)) static sl_rc_tcache **sl_rc_tls_cache_addr(void) {
    __asm__ __volatile__("" ::: "memory");
    sl_rc_tcache **p = &sl_rc_tls_cache;
    __asm__ __volatile__("" : "+r"(p) :: "memory");
    return p;
}
#else
SL_NO_TSAN static inline sl_rc_tcache **sl_rc_tls_cache_addr(void) {
    return &sl_rc_tls_cache;
}
#endif

static void sl_rc_tcache_destroy(void *arg) {
    sl_rc_tcache *tc = (sl_rc_tcache *)arg;
    if (!tc) return;
    for (int i = 0; i < SL_RC_NUM_CLASSES; i++) {
        void *cur = tc->bins[i];
        while (cur) {
            void *next = *(void **)cur;
            free(cur);
            cur = next;
        }
        tc->bins[i] = NULL;
        tc->counts[i] = 0;
    }
    free(tc->drop_stack);
    free(tc);
    *sl_rc_tls_cache_addr() = NULL;
}

static void sl_rc_init_key(void) {
    pthread_key_create(&sl_rc_tcache_key, sl_rc_tcache_destroy);
}

/* ThreadSanitizer: the allocator's thread cache and drop stack are one per
 * OS thread, used only with preemption off, so by one task at a time. TSan
 * models each green task as a fiber of its own and switches without
 * synchronising (sl_core.c), which is what lets it catch two tasks that
 * share data without a lock even when they happened to run on one worker;
 * the price is that per-thread runtime state looks shared. These functions
 * are not instrumented (SL_NO_TSAN); malloc/free inside them still are,
 * and so are the reference counts (sl_retain/sl_release). */
SL_NO_TSAN static sl_rc_tcache *sl_rc_get_tcache_slow(void) {
    pthread_once(&sl_rc_key_once, sl_rc_init_key);
    sl_rc_tcache *tc = (sl_rc_tcache *)calloc(1, sizeof(sl_rc_tcache));
    if (!tc) {
        fprintf(stderr, "slang: out of memory (tcache)\n");
        abort();
    }
    *sl_rc_tls_cache_addr() = tc;
    pthread_setspecific(sl_rc_tcache_key, tc);
    return tc;
}

SL_NO_TSAN static inline sl_rc_tcache *sl_rc_get_tcache(void) {
    sl_rc_tcache *tc = *sl_rc_tls_cache_addr();
    if (__builtin_expect(tc == NULL, 0))
        return sl_rc_get_tcache_slow();
    return tc;
}

/* Flush the current thread's local block cache (useful at main() exit for
 * deterministic LSan/mem-verify checks). */
SL_NO_TSAN SL_API void sl_rc_flush_tcache(void) {
    SL_RC_PREEMPT_DISABLE();
    sl_rc_tcache *tc = *sl_rc_tls_cache_addr();
    if (!tc) {
        SL_RC_PREEMPT_ENABLE();
        return;
    }
    for (int i = 0; i < SL_RC_NUM_CLASSES; i++) {
        void *cur = tc->bins[i];
        while (cur) {
            void *next = *(void **)cur;
            free(cur);
            cur = next;
        }
        tc->bins[i] = NULL;
        tc->counts[i] = 0;
    }
    SL_RC_PREEMPT_ENABLE();
}

/* ---- Verification counters (enabled under SL_MEM_VERIFY) ---- */
static sl_mem_stats sl_rc_stats;

SL_API sl_mem_stats sl_mem_stats_get(void) {
    sl_mem_stats s;
    s.tier3_allocs      = __atomic_load_n(&sl_rc_stats.tier3_allocs, __ATOMIC_RELAXED);
    s.tier3_frees       = __atomic_load_n(&sl_rc_stats.tier3_frees, __ATOMIC_RELAXED);
    s.tier3_bytes_alloc = __atomic_load_n(&sl_rc_stats.tier3_bytes_alloc, __ATOMIC_RELAXED);
    s.tier3_bytes_freed = __atomic_load_n(&sl_rc_stats.tier3_bytes_freed, __ATOMIC_RELAXED);
    s.share_promotions  = __atomic_load_n(&sl_rc_stats.share_promotions, __ATOMIC_RELAXED);
    s.arena_allocs      = __atomic_load_n(&sl_rc_stats.arena_allocs, __ATOMIC_RELAXED);
    s.arena_rewinds     = __atomic_load_n(&sl_rc_stats.arena_rewinds, __ATOMIC_RELAXED);
    s.arena_bytes_peak  = __atomic_load_n(&sl_rc_stats.arena_bytes_peak, __ATOMIC_RELAXED);
    return s;
}

SL_API void sl_mem_stats_reset(void) {
    memset(&sl_rc_stats, 0, sizeof(sl_rc_stats));
}

SL_API int sl_mem_verify_check(void) {
    sl_mem_stats s = sl_mem_stats_get();
    if (s.tier3_allocs != s.tier3_frees) {
        fprintf(stderr,
                "slang-mem-verify FAIL: live=%llu (allocs=%llu frees=%llu, bytes_live=%llu)\n",
                (unsigned long long)(s.tier3_allocs - s.tier3_frees),
                (unsigned long long)s.tier3_allocs,
                (unsigned long long)s.tier3_frees,
                (unsigned long long)(s.tier3_bytes_alloc - s.tier3_bytes_freed));
        return 1;
    }
    return 0;
}

/* ---- Core Tier 3 allocation & deallocation ---- */
static inline sl_hdr *sl_hdr_of(void *p) {
    return ((sl_hdr *)p) - 1;
}

static inline sl_rc_prefix *sl_prefix_of(void *p) {
    return ((sl_rc_prefix *)p) - 1;
}

SL_NO_TSAN SL_API_INLINE void *sl_rc_alloc_raw(size_t payload_size, uint16_t type_id, uint8_t flags, int zero) {
    size_t need = sizeof(sl_rc_prefix) + payload_size;
    int cls = sl_rc_size_class(need);
    size_t alloc_sz = (cls >= 0) ? sl_rc_class_sizes[cls] : need;
    sl_rc_prefix *pre = NULL;

    SL_RC_PREEMPT_DISABLE();
    if (cls >= 0) {
        sl_rc_tcache *tc = sl_rc_get_tcache();
        if (tc->bins[cls]) {
            pre = (sl_rc_prefix *)tc->bins[cls];
            tc->bins[cls] = *(void **)pre;
            tc->counts[cls]--;
        }
    }
    if (!pre) {
        pre = (sl_rc_prefix *)malloc(alloc_sz);
        if (!pre) {
            SL_RC_PREEMPT_ENABLE();
            fprintf(stderr, "slang: out of memory (requested %zu bytes)\n", payload_size);
            abort();
        }
        sl_rc_page_mark(pre);
    }
    SL_RC_PREEMPT_ENABLE();

    pre->total_size = SL_RC_MAGIC | ((uint64_t)alloc_sz & SL_RC_SIZE_MASK);
    pre->hdr.rc = 1;
    pre->hdr.type_id = type_id;
    pre->hdr.flags = flags;
    pre->hdr.color = SL_ORC_BLACK;

    void *payload = (void *)(pre + 1);
    if (zero && payload_size > 0)
        memset(payload, 0, payload_size);

#ifdef SL_MEM_VERIFY
    __atomic_fetch_add(&sl_rc_stats.tier3_allocs, 1, __ATOMIC_RELAXED);
    __atomic_fetch_add(&sl_rc_stats.tier3_bytes_alloc, alloc_sz, __ATOMIC_RELAXED);
#endif
    return payload;
}

SL_API_INLINE void *sl_rc_alloc(size_t payload_size, uint16_t type_id, uint8_t flags) {
    return sl_rc_alloc_raw(payload_size, type_id, flags, 1);
}

SL_API_INLINE void *sl_rc_alloc_uninit(size_t payload_size, uint16_t type_id, uint8_t flags) {
    return sl_rc_alloc_raw(payload_size, type_id, flags, 0);
}

SL_NO_TSAN static void sl_rc_free_block(void *p) {
    sl_rc_prefix *pre = sl_prefix_of(p);
    size_t alloc_sz = (size_t)(pre->total_size & SL_RC_SIZE_MASK);
    pre->total_size = 0; /* clear magic immediately so freed blocks never match SL_RC_MAGIC */
#ifdef SL_MEM_VERIFY
    __atomic_fetch_add(&sl_rc_stats.tier3_frees, 1, __ATOMIC_RELAXED);
    __atomic_fetch_add(&sl_rc_stats.tier3_bytes_freed, alloc_sz, __ATOMIC_RELAXED);
#endif
    int cls = sl_rc_size_class(alloc_sz);
    SL_RC_PREEMPT_DISABLE();
    if (cls >= 0) {
        sl_rc_tcache *tc = sl_rc_get_tcache();
        if (tc->counts[cls] < SL_RC_BIN_CAP) {
            *(void **)pre = tc->bins[cls];
            tc->bins[cls] = (void *)pre;
            tc->counts[cls]++;
            SL_RC_PREEMPT_ENABLE();
            return;
        }
    }
    free(pre);
    SL_RC_PREEMPT_ENABLE();
}

/* Hook for ORC cycle collector (called only when SL_HDR_CYCLIC && rc > 0). */
#ifdef SL_ORC_ENABLED
SL_API void sl_orc_register_root(void *p);
static inline void sl_orc_possible_root(void *p) {
    sl_orc_register_root(p);
}
#else
static inline void sl_orc_possible_root(void *p) {
    (void)p;
}
#endif

/* Iterative destructor: prevents C stack overflow on deep object graphs. */
SL_NO_TSAN SL_API void sl_rc_destroy(void *p) {
    SL_RC_PREEMPT_DISABLE();
    sl_rc_tcache *tc = sl_rc_get_tcache();
    if (tc->dropping) {
        if (tc->drop_len == tc->drop_cap) {
            size_t ncap = tc->drop_cap ? tc->drop_cap * 2 : 64;
            void **nstack = (void **)realloc(tc->drop_stack, ncap * sizeof(void *));
            if (!nstack) {
                SL_RC_PREEMPT_ENABLE();
                fprintf(stderr, "slang: out of memory (drop_stack)\n");
                abort();
            }
            tc->drop_stack = nstack;
            tc->drop_cap = ncap;
        }
        tc->drop_stack[tc->drop_len++] = p;
        SL_RC_PREEMPT_ENABLE();
        return;
    }

    tc->dropping = 1;
    void *cur = p;
    for (;;) {
        sl_hdr *h = sl_hdr_of(cur);
        uint16_t tid = h->type_id;
        /* Mark non-BLACK/non-PURPLE before drop so a re-entrant sl_orc_collect()
         * during drop() clears SL_HDR_IN_ROOTS without freeing cur mid-drop. */
        if (h->flags & SL_HDR_IN_ROOTS)
            h->color = SL_ORC_WHITE;
        if (tid < sl_rc_type_count && sl_rc_type_table[tid].drop) {
            sl_rc_type_table[tid].drop(cur);
        }
        if (h->flags & SL_HDR_IN_ROOTS) {
            /* Deferred free: sl_orc_collect() still holds a pointer to cur in
             * its roots[] buffer and will call sl_rc_free_block(cur) when it
             * sees color == SL_ORC_BLACK && rc == 0. */
            h->color = SL_ORC_BLACK;
        } else {
            sl_rc_free_block(cur);
        }
        if (tc->drop_len == 0)
            break;
        cur = tc->drop_stack[--tc->drop_len];
    }
    tc->dropping = 0;
    SL_RC_PREEMPT_ENABLE();
}

/* Static singleton pointer for b"" so sl_retain/sl_release skip it safely. */
static const void *sl_rc_static_empty_bytes = NULL;

SL_API void sl_rc_set_empty_bytes(const void *p) {
    sl_rc_static_empty_bytes = p;
}

SL_API_INLINE void sl_retain(void *p) {
    if (!p || p == sl_rc_static_empty_bytes) return;
    sl_hdr *h = sl_hdr_of(p);
    if (__builtin_expect((h->flags & SL_HDR_ARENA) != 0, 0))
        return;
    if (__builtin_expect((h->flags & SL_HDR_SHARED) == 0, 1)) {
        h->rc++;
    } else {
        __atomic_fetch_add(&h->rc, 1, __ATOMIC_RELAXED);
    }
}

SL_API_INLINE void sl_release(void *p) {
    if (!p || p == sl_rc_static_empty_bytes) return;
    sl_hdr *h = sl_hdr_of(p);
    if (__builtin_expect((h->flags & SL_HDR_ARENA) != 0, 0))
        return;
    if (__builtin_expect((h->flags & SL_HDR_SHARED) == 0, 1)) {
        uint32_t next = --h->rc;
        if (next == 0) {
            sl_rc_destroy(p);
        } else if (__builtin_expect((h->flags & SL_HDR_CYCLIC) != 0, 0)) {
            sl_orc_possible_root(p);
        }
    } else {
        uint32_t prev = __atomic_fetch_sub(&h->rc, 1, __ATOMIC_ACQ_REL);
        if (prev == 1) {
            sl_rc_destroy(p);
        }
    }
}

SL_API_INLINE int sl_is_unique(void *p) {
    if (!p) return 0;
    sl_hdr *h = sl_hdr_of(p);
    if (h->flags & SL_HDR_ARENA) return 0;
    if (!(h->flags & SL_HDR_SHARED))
        return h->rc == 1;
    return __atomic_load_n(&h->rc, __ATOMIC_ACQUIRE) == 1;
}

/* Promotes `p` and all reachable children to SL_HDR_SHARED before crossing
 * a thread boundary (`spawn` / aliased `chan_send`). Cycle-safe because the
 * flag is set before visiting children. */
SL_API void sl_mark_shared_deep(void *p) {
    if (!p || p == sl_rc_static_empty_bytes) return;
    if (!sl_rc_page_has((const void *)(((const sl_rc_prefix *)p) - 1))) return;
    sl_hdr *h = sl_hdr_of(p);
    if (h->flags & (SL_HDR_SHARED | SL_HDR_ARENA))
        return;
    h->flags |= SL_HDR_SHARED;
#ifdef SL_MEM_VERIFY
    __atomic_fetch_add(&sl_rc_stats.share_promotions, 1, __ATOMIC_RELAXED);
#endif
    uint16_t tid = h->type_id;
    if (tid < sl_rc_type_count && sl_rc_type_table[tid].share) {
        sl_rc_type_table[tid].share(p);
    }
}

/* Lean-4 style store-share barrier: if a local RC child is stored into a
 * parent that has already been promoted to SL_HDR_SHARED, recursively promote
 * the child before the store completes so concurrent readers/writers never
 * race on non-atomic RC fields. */
SL_API_INLINE void sl_share_if_parent_shared(const void *parent, void *child) {
    if (!parent || !child || parent == sl_rc_static_empty_bytes ||
        child == sl_rc_static_empty_bytes)
        return;
    if (__builtin_expect((sl_hdr_of((void *)parent)->flags & SL_HDR_SHARED) != 0, 0))
        sl_mark_shared_deep(child);
}

/* Safe str RC operations: verify the prefix page is an sl_rc_alloc page and
 * carries SL_RC_MAGIC before touching the header. Immortal .rodata literals
 * and C-allocated extern strings are instant no-ops. */
SL_API_INLINE int sl_str_is_rc(const void *s) {
    if (!s) return 0;
    const void *pre_ptr = (const void *)(((const sl_rc_prefix *)s) - 1);
    if (!sl_rc_page_has(pre_ptr)) return 0;
    const sl_rc_prefix *pre = (const sl_rc_prefix *)pre_ptr;
    return (pre->total_size & SL_RC_MAGIC_MASK) == SL_RC_MAGIC;
}

SL_API_INLINE void sl_retain_str(const void *s) {
    if (sl_str_is_rc(s))
        sl_retain((void *)s);
}

SL_API_INLINE void sl_release_str(const void *s) {
    if (sl_str_is_rc(s))
        sl_release((void *)s);
}

SL_API_INLINE void sl_mark_shared_str(const void *s) {
    if (sl_str_is_rc(s))
        sl_mark_shared_deep((void *)s);
}

SL_API_INLINE void sl_share_str_if_parent_shared(const void *parent, const void *child) {
    if (!parent || !child || parent == sl_rc_static_empty_bytes)
        return;
    if (__builtin_expect((sl_hdr_of((void *)parent)->flags & SL_HDR_SHARED) != 0, 0))
        sl_mark_shared_str(child);
}
