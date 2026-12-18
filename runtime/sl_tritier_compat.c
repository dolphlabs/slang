/* Slang Tri-Tier Runtime Compatibility Bridge (replaces runtime/sl_gc.c
 * completely when --mem=tritier is active).
 *
 * Zero tracing GC, zero stop-the-world pauses, zero global GC mutexes,
 * zero write barriers, and zero leaf-loop GC poll overhead.
 */

#include <stdatomic.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#ifndef SL_API
#define SL_API static
#endif
#ifndef SL_API_INLINE
#define SL_API_INLINE static inline
#endif
#ifndef SL_GC_NO_ASAN
#if defined(__clang__) || defined(__GNUC__)
#define SL_GC_NO_ASAN __attribute__((no_sanitize("address")))
#else
#define SL_GC_NO_ASAN
#endif
#endif

/* Dummy GC stats (always 0 pauses / 0 majors under Tri-Tier). */
static _Atomic unsigned long long sl_gc_rt_majors = 0;
static _Atomic unsigned long long sl_gc_rt_pause_ns_total = 0;
static _Atomic unsigned long long sl_gc_rt_pause_ns_max = 0;
static _Atomic unsigned long long sl_gc_rt_live_bytes = 0;
static _Atomic unsigned long long sl_gc_minors_done = 0;
static _Atomic unsigned long long sl_gc_bytes_since_collect = 0;
static _Atomic int                sl_gc_stop_requested = 0;

static void sl_prof_heap_format(long nworkers, unsigned long long rss,
                                unsigned long long peak, char **out,
                                size_t *out_len) {
    char tmp[256];
    sl_mem_stats st = sl_mem_stats_get();
    int n = snprintf(tmp, sizeof(tmp),
                     "# heap profile: tritier workers=%ld rss=%llu peak=%llu allocs=%llu frees=%llu bytes=%llu\n",
                     nworkers, rss, peak,
                     (unsigned long long)st.tier3_allocs,
                     (unsigned long long)st.tier3_frees,
                     (unsigned long long)st.tier3_bytes_alloc);
    if (n < 0) n = 0;
    char *buf = (char *)malloc((size_t)n + 1);
    if (buf) memcpy(buf, tmp, (size_t)n + 1);
    *out = buf;
    *out_len = (size_t)n;
}
static _Thread_local _Atomic int  sl_rt_gc_blocked = 0;

typedef struct sl_gc_thread {
    int pool_slot;
} sl_gc_thread;
static _Thread_local sl_gc_thread sl_rt_gc_reg;

/* Minimal placeholder for runtime_core/pool references. */
typedef struct sl_gc_obj {
    void (*trace)(void *, void (*)(void *));
    uint8_t gen;
    uint8_t remembered;
} sl_gc_obj;

static inline void sl_gc_cpu_relax(void) {
#if defined(__aarch64__) || defined(__arm64__)
    __asm__ volatile("yield" ::: "memory");
#elif defined(__x86_64__) || defined(__i386__)
    __asm__ volatile("pause" ::: "memory");
#endif
}

static void sl_gc_nursery_set_max(size_t n) {
    (void)n;
}

SL_API void sl_gc_register_thread(void) {
    /* Ensure main thread has a valid current task slot just like sl_gc.c did. */
    if (!sl_rt_cur()) {
        static _Thread_local sl_task sl_rt_task_storage;
        SL_RT_TLS_SET_CUR(&sl_rt_task_storage);
    }
}

SL_API void sl_gc_unregister_thread(void) {
    sl_orc_shutdown_thread();
    sl_rc_flush_tcache();
}

SL_API_INLINE int sl_gc_poll_needed(void) {
    return 0; /* Constant-folded out of every leaf loop by Clang/GCC */
}

SL_API_INLINE void sl_rt_gc_checkin(void) {
    /* No-op: no stop-the-world GC */
}

SL_API void sl_gc_collect(void) {
    sl_orc_collect();
}

SL_API void sl_gc_remember(void *obj) {
    (void)obj; /* No generational write barrier */
}

SL_API void sl_gc_remember_obj(sl_gc_obj *h) {
    (void)h;
}

static void sl_gc_flush_task(sl_task *t) {
    if (t) {
        sl_t2_arena_destroy(&t->t2_arena);
    }
}

SL_API_INLINE sl_t2_arena *sl_task_arena(void) {
    return &sl_rt_cur()->t2_arena;
}

static void sl_gc_task_idle(sl_task *t) {
    (void)t;
}

static void sl_gc_mark_inline_bytes(const void *p, size_t n, void (*mark)(void *)) {
    (void)p;
    (void)n;
    (void)mark;
}

/* ---- Allocation shims routed directly to Tier 3 thread-local allocator ---- */

SL_API void *sl_gc_alloc_gen(size_t n,
                             void (*trace)(void *, void (*)(void *)),
                             void (*fini)(void *), const void *owner) {
    (void)trace;
    (void)fini;
    (void)owner;
    return sl_rc_alloc(n, 0, 0);
}

SL_API void *sl_gc_alloc_leaf_uninit(size_t n,
                                     void (*trace)(void *, void (*)(void *))) {
    (void)trace;
    return sl_rc_alloc_uninit(n, 0, 0);
}

SL_API void *sl_gc_alloc_fin(size_t n,
                             void (*trace)(void *, void (*)(void *)),
                             void (*fini)(void *)) {
    (void)trace;
    (void)fini;
    return sl_rc_alloc(n, 0, 0);
}

SL_API void *sl_gc_alloc(size_t n,
                         void (*trace)(void *, void (*)(void *))) {
    (void)trace;
    return sl_rc_alloc(n, 0, 0);
}

SL_API void *sl_gc_alloc_owned(size_t n, const void *owner) {
    (void)owner;
    return sl_rc_alloc(n, 0, 0);
}

/* Every caller grows a buffer it alone holds until it hands the result over
 * (the json and inspect string builders, the json string parser), so the
 * old block is freed here. Left for a collector that no longer exists, each
 * growth leaked the block it outgrew: json.encode of a 200-field struct
 * lost about 2 KB a call, inspect() about 8 KB. */
SL_API void *sl_gc_realloc(void *old, size_t newn) {
    if (!old) return sl_rc_alloc(newn, 0, 0);
    sl_rc_prefix *pre = sl_prefix_of(old);
    size_t old_payload = (size_t)(pre->total_size & SL_RC_SIZE_MASK) - sizeof(sl_rc_prefix);
    void *nw = sl_rc_alloc(newn, pre->hdr.type_id, pre->hdr.flags);
    size_t copy = old_payload < newn ? old_payload : newn;
    if (copy > 0) memcpy(nw, old, copy);
    sl_rc_free_block(old);
    return nw;
}

/* Owned internal buffers (sl_arr->data, sl_map->keys/vals/order/state) have a
 * single owner container, so the old buffer is freed immediately on growth! */
SL_API void *sl_gc_realloc_owned(void *old, size_t newn, const void *owner) {
    (void)owner;
    void *nw = sl_rc_alloc(newn, 0, 0);
    if (old) {
        sl_rc_prefix *pre = sl_prefix_of(old);
        size_t old_payload = (size_t)(pre->total_size & SL_RC_SIZE_MASK) - sizeof(sl_rc_prefix);
        size_t copy = old_payload < newn ? old_payload : newn;
        if (copy > 0) memcpy(nw, old, copy);
        sl_rc_free_block(old);
    }
    return nw;
}
