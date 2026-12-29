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

#ifndef SL_RC_H
#include "sl_rc.h"
#endif

#ifndef SL_MEM_H
#include "sl_mem.h"
#endif

#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* sl_core.c defines it; a standalone build of this file (the runtime unit
   tests) has no TSan annotations. */
#ifndef SL_NO_TSAN
#define SL_NO_TSAN
#endif

/* 0 in a program none of whose types can be in a reference cycle: nothing
   is ever SL_HDR_TRACED, and the tests for it are compiled out. */
#ifndef SL_ANY_TRACED
#define SL_ANY_TRACED 1
#endif

/* SL_RC_STANDALONE: built on its own by the allocator's unit tests
   (tests/runtime/test_rc.c, test_arena_orc.c), with no scheduler to keep
   from preempting it. */
#ifdef SL_RC_STANDALONE
#define SL_RC_PREEMPT_DISABLE() ((void)0)
#define SL_RC_PREEMPT_ENABLE()  ((void)0)
#else
#define SL_RC_PREEMPT_DISABLE() sl_rt_preempt_disable()
#define SL_RC_PREEMPT_ENABLE()  sl_rt_preempt_enable()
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
#ifdef SL_MEM_VERIFY
static uint64_t sl_rc_live, sl_rc_peak_live; /* the peak is approximate */
#endif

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

/* SLANG_MEM_TRACE=1 (a --mem-verify build): keep every live block, with
 * its allocation backtrace, so a failed check lists what is left and where
 * it was made. Counts alone said 830 blocks leaked in tests/redis and
 * nothing about which. Off unless asked for: one locked table update per
 * alloc and free. */
#ifdef SL_MEM_VERIFY
#if defined(__APPLE__) || defined(__GLIBC__)
#include <execinfo.h>
#define SL_TRACE_HAVE_BT 1
#endif
#define SL_TRACE_DEPTH 12
#define SL_TRACE_TOMB ((void *)1)
typedef struct {
    void *p;
    uint32_t size;
    uint16_t tid;
    uint16_t depth;
    void *bt[SL_TRACE_DEPTH];
} sl_trace_ent;
static sl_trace_ent *sl_trace_tab;
static size_t sl_trace_cap, sl_trace_used;
static atomic_flag sl_trace_lock = ATOMIC_FLAG_INIT;
static _Atomic int sl_trace_state; /* 0 unknown, 1 off, 2 on */

static int sl_trace_enabled(void) {
    int st = atomic_load_explicit(&sl_trace_state, memory_order_acquire);
    if (st == 0) {
        const char *e = getenv("SLANG_MEM_TRACE");
        st = (e && e[0] && strcmp(e, "0")) ? 2 : 1;
        atomic_store_explicit(&sl_trace_state, st, memory_order_release);
    }
    return st == 2;
}

static size_t sl_trace_slot(void *p, size_t cap) {
    uintptr_t h = (uintptr_t)p >> 4;
    h ^= h >> 17;
    h *= 0x9E3779B97F4A7C15ull;
    return (size_t)(h & (cap - 1));
}

/* Called with sl_trace_lock held. */
static void sl_trace_grow(void) {
    size_t ncap = sl_trace_cap ? sl_trace_cap * 2 : 4096;
    sl_trace_ent *nt = (sl_trace_ent *)calloc(ncap, sizeof(sl_trace_ent));
    if (!nt) {
        fputs("slang-mem-trace: out of memory, tracing stops\n", stderr);
        atomic_store_explicit(&sl_trace_state, 1, memory_order_release);
        return;
    }
    size_t used = 0;
    for (size_t i = 0; i < sl_trace_cap; i++) {
        sl_trace_ent *e = &sl_trace_tab[i];
        if (!e->p || e->p == SL_TRACE_TOMB)
            continue;
        size_t j = sl_trace_slot(e->p, ncap);
        while (nt[j].p)
            j = (j + 1) & (ncap - 1);
        nt[j] = *e;
        used++;
    }
    free(sl_trace_tab);
    sl_trace_tab = nt;
    sl_trace_cap = ncap;
    sl_trace_used = used;
}

static void sl_trace_alloc(void *p, size_t size, uint16_t tid) {
    if (!sl_trace_enabled())
        return;
    sl_trace_ent ent;
    memset(&ent, 0, sizeof ent);
    ent.p = p;
    ent.size = (uint32_t)size;
    ent.tid = tid;
    SL_RC_PREEMPT_DISABLE();
#ifdef SL_TRACE_HAVE_BT
    ent.depth = (uint16_t)backtrace(ent.bt, SL_TRACE_DEPTH);
#endif
    while (atomic_flag_test_and_set_explicit(&sl_trace_lock, memory_order_acquire))
        ;
    if ((sl_trace_used + 1) * 2 > sl_trace_cap)
        sl_trace_grow();
    if (sl_trace_tab && sl_trace_enabled()) {
        size_t j = sl_trace_slot(p, sl_trace_cap);
        while (sl_trace_tab[j].p && sl_trace_tab[j].p != SL_TRACE_TOMB)
            j = (j + 1) & (sl_trace_cap - 1);
        if (!sl_trace_tab[j].p)
            sl_trace_used++;
        sl_trace_tab[j] = ent;
    }
    atomic_flag_clear_explicit(&sl_trace_lock, memory_order_release);
    SL_RC_PREEMPT_ENABLE();
}

static void sl_trace_free(void *p) {
    if (!sl_trace_enabled())
        return;
    SL_RC_PREEMPT_DISABLE();
    while (atomic_flag_test_and_set_explicit(&sl_trace_lock, memory_order_acquire))
        ;
    if (sl_trace_tab) {
        size_t j = sl_trace_slot(p, sl_trace_cap);
        while (sl_trace_tab[j].p) {
            if (sl_trace_tab[j].p == p) {
                sl_trace_tab[j].p = SL_TRACE_TOMB;
                break;
            }
            j = (j + 1) & (sl_trace_cap - 1);
        }
    }
    atomic_flag_clear_explicit(&sl_trace_lock, memory_order_release);
    SL_RC_PREEMPT_ENABLE();
}

/* The blocks still live, at most SLANG_MEM_TRACE_MAX (default 40) of
 * them: type, size, count and flags, the first bytes as text, and the
 * allocation backtrace. */
static void sl_trace_report(void) {
    if (!sl_trace_enabled() || !sl_trace_tab)
        return;
    const char *me = getenv("SLANG_MEM_TRACE_MAX");
    long max = me ? atol(me) : 40;
    long shown = 0;
    for (size_t i = 0; i < sl_trace_cap && shown < max; i++) {
        sl_trace_ent *e = &sl_trace_tab[i];
        if (!e->p || e->p == SL_TRACE_TOMB)
            continue;
        const sl_hdr *h = ((const sl_hdr *)e->p) - 1;
        const char *tn = (e->tid < sl_rc_type_count && sl_rc_type_table[e->tid].name)
                             ? sl_rc_type_table[e->tid].name : "?";
        char text[49];
        size_t n = 0;
        const unsigned char *b = (const unsigned char *)e->p;
        for (; n < 48 && n < e->size; n++)
            text[n] = (b[n] >= 32 && b[n] < 127) ? (char)b[n] : '.';
        text[n] = 0;
        fprintf(stderr, "slang-mem-trace: live %p type=%s(%u) size=%u rc=%u flags=0x%x \"%s\"\n",
                e->p, tn, (unsigned)e->tid, (unsigned)e->size, (unsigned)h->rc,
                (unsigned)h->flags, text);
#ifdef SL_TRACE_HAVE_BT
        backtrace_symbols_fd(e->bt, e->depth, 2);
#endif
        shown++;
    }
}

/* SLANG_MEM_STAT=1 (a --mem-verify build): the program's allocation and
 * free counts at exit, however it exits. tests/run_tests.sh takes the
 * difference between two runs for its allocation budgets. */
__attribute__((destructor))
static void sl_mem_stat_atexit(void) {
    if (!getenv("SLANG_MEM_STAT"))
        return;
    sl_mem_stats s = sl_mem_stats_get();
    fprintf(stderr, "slang-mem-stat allocs=%llu frees=%llu bytes=%llu arena_allocs=%llu peak_live=%llu\n",
            (unsigned long long)s.tier3_allocs,
            (unsigned long long)s.tier3_frees,
            (unsigned long long)s.tier3_bytes_alloc,
            (unsigned long long)s.arena_allocs,
            (unsigned long long)__atomic_load_n(&sl_rc_peak_live, __ATOMIC_RELAXED));
}
#else
#define sl_trace_alloc(p, size, tid) ((void)0)
#define sl_trace_free(p) ((void)0)
#define sl_trace_report() ((void)0)
#endif

SL_API int sl_mem_verify_check(void) {
    sl_mem_stats s = sl_mem_stats_get();
    if (s.tier3_allocs != s.tier3_frees) {
        fprintf(stderr,
                "slang-mem-verify FAIL: live=%llu (allocs=%llu frees=%llu, bytes_live=%llu)\n",
                (unsigned long long)(s.tier3_allocs - s.tier3_frees),
                (unsigned long long)s.tier3_allocs,
                (unsigned long long)s.tier3_frees,
                (unsigned long long)(s.tier3_bytes_alloc - s.tier3_bytes_freed));
        sl_trace_report();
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
    uint64_t live = __atomic_add_fetch(&sl_rc_live, 1, __ATOMIC_RELAXED);
    if (live > __atomic_load_n(&sl_rc_peak_live, __ATOMIC_RELAXED))
        __atomic_store_n(&sl_rc_peak_live, live, __ATOMIC_RELAXED);
    __atomic_fetch_add(&sl_rc_stats.tier3_bytes_alloc, alloc_sz, __ATOMIC_RELAXED);
    sl_trace_alloc(payload, payload_size, type_id);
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
    __atomic_fetch_sub(&sl_rc_live, 1, __ATOMIC_RELAXED);
    __atomic_fetch_add(&sl_rc_stats.tier3_bytes_freed, alloc_sz, __ATOMIC_RELAXED);
    sl_trace_free(p);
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
static inline void sl_orc_possible_root(void *p) {
    sl_orc_register_root(p);
}

/* An object just destroyed: is its block to be left to the suspect list it
 * is on (sl_scc.c)? The list may let go of it at this moment, and whichever
 * of the two finds the other finished frees it. */
static inline int sl_rc_kept_by_suspects(sl_hdr *h) {
    if (!SL_ANY_TRACED || !(h->flags & SL_HDR_TRACED) ||
        !(h->flags & SL_HDR_SHARED) ||
        !(__atomic_load_n(&h->rc, __ATOMIC_ACQUIRE) & SL_RC_BUFFERED))
        return 0;
    return (__atomic_fetch_or(&h->rc, SL_RC_DONE, __ATOMIC_ACQ_REL) &
            SL_RC_BUFFERED) != 0;
}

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
        } else if (!sl_rc_kept_by_suspects(h)) {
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

/* The count of a shared block, for the atomic update. GCC 15 reports that
 * update as a write out of bounds (-Wstringop-overflow, "region of size
 * 0") wherever it has inlined the call far enough to pick a pointer's
 * provenance that it cannot match to the header in front of it: a str
 * that sl_str_is_rc has just ruled to be an RC block, a list header from
 * the tcache. The empty asm hides only the provenance, emits nothing, and
 * is on the shared path alone, so the plain count update keeps GCC's
 * check. */
static inline uint32_t *sl_rc_shared_count(sl_hdr *h) {
    uint32_t *rc = &h->rc;
#if defined(__GNUC__) || defined(__clang__)
    __asm__("" : "+r"(rc));
#endif
    return rc;
}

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
        __atomic_fetch_add(sl_rc_shared_count(h), 1, __ATOMIC_RELAXED);
    }
}

/* The collector of shared cycles (sl_scc.c): whether it is on, set once
 * before any task runs, and where a release reports a suspect to it. */
static int sl_scc_on;
/* A release of a shared object that can be in a cycle: one less, and the
 * collector's mark cleared, in one step. As two, a task stopped between
 * them would hide its release from the collector. Returns the count
 * before.
 *
 * One that leaves the object alive makes it a suspect: whatever still
 * refers to it may be a cycle. SL_RC_BUFFERED, set in the same step, says it
 * is on the list, so it is put there once, and keeps its block until the
 * collector has taken it off again, however soon it dies. */
static inline uint32_t sl_rc_release_traced(sl_hdr *h) {
    uint32_t *rc = sl_rc_shared_count(h);
    uint32_t old = __atomic_load_n(rc, __ATOMIC_RELAXED), now;
    do {
        now = (old & ~SL_RC_MARK) - 1;
        if (sl_scc_on && (now & SL_RC_COUNT))
            now |= SL_RC_BUFFERED;
    } while (!__atomic_compare_exchange_n(rc, &old, now, 1, __ATOMIC_ACQ_REL,
                                          __ATOMIC_RELAXED));
    if (now & ~old & SL_RC_BUFFERED)
        sl_scc_suspect(h + 1);
    return old & SL_RC_COUNT;
}

/* Clear the collector's mark on p, if it is an object that can have one: a
 * reference to it is moving out of its slot with no release, or it is a
 * container whose elements are moving between slots. */
static inline void sl_rc_unmark(void *p) {
    sl_hdr *h = sl_hdr_of(p);
    if (!SL_ANY_TRACED ||
        (h->flags & (SL_HDR_SHARED | SL_HDR_TRACED | SL_HDR_ARENA)) !=
        (SL_HDR_SHARED | SL_HDR_TRACED))
        return;
    uint32_t *rc = sl_rc_shared_count(h);
    if (__atomic_load_n(rc, __ATOMIC_RELAXED) & SL_RC_MARK)
        __atomic_fetch_and(rc, ~SL_RC_MARK, __ATOMIC_ACQ_REL);
}

/* ---- The guard ----------------------------------------------------------
 * The collector of shared cycles copies the references an object holds
 * while the program runs. A store into such an object replaces one under a
 * short lock, and the collector copies under the same lock: otherwise it
 * could read an enum's new tag with its old payload, a list's storage as a
 * push frees it, or a reference released before it is counted.
 *
 * The locks are a fixed table, chosen by the address of the slot written (a
 * list's or map's header, for an operation on the whole of it): a store
 * through a `&mut` does not know which object its slot is in. A store takes
 * one lock and holds it for a few instructions, with preemption off, and
 * nothing is released or waited for inside. */
#define SL_GUARD_LOCKS 128
typedef struct {
    _Alignas(64) uint32_t held;
} sl_guard_lock_t;
static sl_guard_lock_t sl_guards[SL_GUARD_LOCKS];

static inline int sl_rc_is_guarded(const void *p) {
    return SL_ANY_TRACED &&
           (sl_hdr_of((void *)p)->flags & (SL_HDR_SHARED | SL_HDR_TRACED)) ==
               (SL_HDR_SHARED | SL_HDR_TRACED);
}

static inline uint32_t sl_guard_index(uintptr_t addr) {
    uintptr_t pg = addr >> 12;
    return (uint32_t)((pg ^ (pg >> 7)) % SL_GUARD_LOCKS);
}

/* Take a spin lock, with preemption off already. */
static void sl_guard_spin(uint32_t *g) {
    int spins = 0;
    while (__atomic_exchange_n(g, 1, __ATOMIC_ACQUIRE)) {
        /* Held for a few instructions, unless its thread lost its core. */
        while (__atomic_load_n(g, __ATOMIC_RELAXED))
            if (++spins > 200)
                sched_yield();
    }
}

/* Lock the guard covering `addr`; the result is what sl_guard_leave
 * takes. */
SL_API void *sl_guard_enter(const void *addr) {
    uint32_t *g = &sl_guards[sl_guard_index((uintptr_t)addr)].held;
    SL_RC_PREEMPT_DISABLE();
    sl_guard_spin(g);
    return g;
}

SL_API void sl_guard_leave(void *guard) {
    __atomic_store_n((uint32_t *)guard, 0, __ATOMIC_RELEASE);
    SL_RC_PREEMPT_ENABLE();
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
        } else if (__builtin_expect((h->flags & SL_HDR_CYCLIC) != 0, 0) &&
                   h->color != SL_ORC_PURPLE) {
            /* purple: already waiting in the buffer, nothing to add */
            sl_orc_possible_root(p);
        }
    } else {
        uint32_t prev = SL_ANY_TRACED && __builtin_expect((h->flags & SL_HDR_TRACED) != 0, 0)
                            ? sl_rc_release_traced(h)
                            : __atomic_fetch_sub(sl_rc_shared_count(h), 1,
                                                 __ATOMIC_ACQ_REL);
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
    return (__atomic_load_n(&h->rc, __ATOMIC_ACQUIRE) & SL_RC_COUNT) == 1;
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
    /* A shared object is never in a root buffer: trial deletion over it
       would race the other tasks' atomic counts, and a buffer holds only
       what its own task alone touches. This task owns p until it is
       shared, so p can only be in this task's buffer. */
    if (h->flags & SL_HDR_IN_ROOTS)
        sl_orc_forget_root(p);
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

/* A str is either a literal, which has no header, or a block of sl_rc_alloc.
 * Nothing else reaches slang as a str: text from C is copied on the way in
 * (sl_strdup in extern results, export arguments and c.str). So "does it have
 * a header?" is "is it outside this program's own image?", two compares with
 * addresses the linker supplies, and no memory is read.
 *
 * The runtime is compiled into each executable or library, so the image is
 * always the one that holds the literals. */
#if defined(__APPLE__)
extern const char sl_img_lo[] __asm("___dso_handle");
extern const char sl_img_hi[] __asm("segment$end$__DATA");
#define SL_HAS_IMAGE_BOUNDS 1
#elif defined(__linux__)
/* Hidden, so that a library gets its own bounds and not the executable's.
 * Under their real names: GCC drops the visibility of one with an asm label. */
extern const char __ehdr_start[] __attribute__((visibility("hidden")));
extern const char _end[] __attribute__((visibility("hidden")));
#define sl_img_lo __ehdr_start
#define sl_img_hi _end
#define SL_HAS_IMAGE_BOUNDS 1
#endif

#if !defined(SL_HAS_IMAGE_BOUNDS) || defined(SL_MEM_VERIFY)
/* The same answer from the block itself: its page has held an sl_rc_alloc
 * block and its header carries SL_RC_MAGIC. */
SL_API_INLINE int sl_str_has_magic(const void *s) {
    if (!s) return 0;
    const sl_rc_prefix *pre = (const sl_rc_prefix *)s - 1;
    return sl_rc_page_has(pre) &&
           (pre->total_size & SL_RC_MAGIC_MASK) == SL_RC_MAGIC;
}
#endif

SL_API_INLINE int sl_str_is_rc(const void *s) {
#ifdef SL_HAS_IMAGE_BOUNDS
    int rc = s && (uintptr_t)s - (uintptr_t)sl_img_lo >=
                      (uintptr_t)sl_img_hi - (uintptr_t)sl_img_lo;
#ifdef SL_MEM_VERIFY
    /* A str from memory slang did not allocate, or one already freed. */
    if (rc != sl_str_has_magic(s)) {
        fprintf(stderr, "slang-mem-verify FAIL: str %p is %s\n", s,
                rc ? "neither a literal nor a live block"
                   : "a block inside the program's image");
        abort();
    }
#endif
    return rc;
#else
    return sl_str_has_magic(s);
#endif
}

SL_API_INLINE void sl_retain_str(const void *s) {
    if (sl_str_is_rc(s))
        sl_retain((void *)s);
}

SL_API_INLINE void sl_release_str(const void *s) {
    if (!sl_str_is_rc(s))
        return;
    /* The last owner of a str no other task has: nothing in it to drop and
     * no cycle it can be in, so its block goes straight back. The type is
     * asked because this is also how a slot that may hold a literal is let
     * go (sl_slot_op), and that may be any object. The count is read last:
     * another task may be changing that of a shared one. */
    const sl_hdr *h = (const sl_hdr *)s - 1;
    if (__builtin_expect(h->type_id == SL_TID_RAW && !h->flags && h->rc == 1,
                         1))
        sl_rc_free_block((void *)s);
    else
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
