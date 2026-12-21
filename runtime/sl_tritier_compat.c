/* What took the tracing collector's place (runtime/sl_gc.c, removed):
 * thread registration, the per-task arena's teardown, the heap profile,
 * and the raw RC block allocators the rest of the runtime builds on. */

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
/* A spin loop's pause between polls. */
static inline void sl_cpu_relax(void) {
#if defined(__aarch64__) || defined(__arm64__)
    __asm__ volatile("yield" ::: "memory");
#elif defined(__x86_64__) || defined(__i386__)
    __asm__ volatile("pause" ::: "memory");
#endif
}

SL_API void sl_rt_register_thread(void) {
    /* every thread that runs tasks has a current task, its own placeholder
       between tasks */
    if (!sl_rt_cur()) {
        static _Thread_local sl_task sl_rt_task_storage;
        SL_RT_TLS_SET_CUR(&sl_rt_task_storage);
    }
}

SL_API void sl_rt_unregister_thread(void) {
    sl_orc_shutdown_thread();
    sl_rc_flush_tcache();
}

static void sl_task_drop_arena(sl_task *t) {
    if (t) {
        sl_t2_arena_destroy(&t->t2_arena);
    }
}

SL_API_INLINE sl_t2_arena *sl_task_arena(void) {
    return &sl_rt_cur()->t2_arena;
}

/* ---- Raw RC blocks ----
 * A block of type 0 (no drop function): a string, a buffer, a box the
 * caller fills. sl_alloc zeroes it; sl_alloc_uninit does not, for a caller
 * that writes every byte. They took a tracer, a finalizer and an owner for
 * the tracing collector; nothing read them. */
SL_API void *sl_alloc(size_t n) {
    return sl_rc_alloc(n, 0, 0);
}

SL_API void *sl_alloc_uninit(size_t n) {
    return sl_rc_alloc_uninit(n, 0, 0);
}

/* Every caller grows a buffer it alone holds until it hands the result over
 * (the json and inspect string builders, the json string parser), so the
 * old block is freed here. Left for a collector that no longer exists, each
 * growth leaked the block it outgrew: json.encode of a 200-field struct
 * lost about 2 KB a call, inspect() about 8 KB. */
SL_API void *sl_realloc(void *old, size_t newn) {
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
SL_API void *sl_realloc_buf(void *old, size_t newn) {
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
