/* Slang Tier 3 Per-Task ORC Cycle Collector (Bacon-Rajan Trial Deletion).
 *
 * ONLY invoked for objects whose type is in a compile-time recursive type SCC
 * (SL_HDR_CYCLIC flag set). Acyclic types (99%+ of backend structs) NEVER
 * touch this code.
 *
 * Thread-local root buffer: zero global locks, zero stop-the-world pauses.
 */

#ifndef SL_MEM_H
#include "sl_mem.h"
#endif

#include <stdlib.h>
#include <string.h>

#ifndef SL_API
#define SL_API static
#endif

#ifndef SL_ORC_STATE_DEFINED /* defined with sl_task in sl_core.c */
typedef struct sl_orc_state {
    void **roots;
    size_t len;
    size_t cap;
    size_t threshold;
} sl_orc_state;
#endif

static _Thread_local sl_orc_state sl_orc_tls;

#if defined(__GNUC__) || defined(__clang__)
__attribute__((noinline)) static sl_orc_state *sl_orc_tls_addr(void) {
    __asm__ __volatile__("" ::: "memory");
    sl_orc_state *p = &sl_orc_tls;
    __asm__ __volatile__("" : "+r"(p) :: "memory");
    return p;
}
#else
static inline sl_orc_state *sl_orc_tls_addr(void) {
    return &sl_orc_tls;
}
#endif

/* The buffer of whatever is running: the current task's, or this thread's
 * (between tasks the current task is the thread's own placeholder, set by
 * sl_worker_after_switch). Called with preemption disabled, so the task
 * cannot move while it uses the buffer. */
static sl_orc_state *sl_orc_state_here(void) {
#ifdef SL_ORC_STATE_DEFINED
    sl_task *t = sl_rt_cur();
    if (t)
        return &t->orc;
#endif
    return sl_orc_tls_addr();
}

static void sl_orc_push_root(void *p) {
    sl_hdr *h = sl_hdr_of(p);
    if (h->flags & SL_HDR_IN_ROOTS) return;
    h->flags |= SL_HDR_IN_ROOTS;
    sl_orc_state *st = sl_orc_state_here();
    if (st->len == st->cap) {
        size_t ncap = st->cap ? st->cap * 2 : 64;
        void **nr = (void **)realloc(st->roots, ncap * sizeof(void *));
        if (!nr) abort();
        st->roots = nr;
        st->cap = ncap;
    }
    st->roots[st->len++] = p;
}

/* Forward declarations for Bacon-Rajan 3 phases */
static void sl_orc_mark_gray(void *p);
static void sl_orc_scan(void *p);
static void sl_orc_scan_black(void *p);
static void sl_orc_collect_white(void *p, void ***garbage, size_t *glen, size_t *gcap);

/* Whether a child takes part in trial deletion: an object of a cyclic
 * type, or a list or map (which may hold one; see sl_visit_arr). */
static inline int sl_orc_traced(const sl_hdr *h) {
    return (h->flags & SL_HDR_CYCLIC) || h->type_id == SL_TID_ARR ||
           h->type_id == SL_TID_MAP;
}

static void sl_orc_visit_children(void *p, void (*cb)(void *, void *), void *ctx) {
    sl_hdr *h = sl_hdr_of(p);
    uint16_t tid = h->type_id;
    if (tid < sl_rc_type_count && sl_rc_type_table[tid].visit) {
        sl_rc_type_table[tid].visit(p, cb, ctx);
    }
}

static void sl_orc_cb_mark_gray(void *child, void *ctx) {
    (void)ctx;
    if (!child) return;
    sl_hdr *h = sl_hdr_of(child);
    if (h->flags & (SL_HDR_ARENA | SL_HDR_SHARED)) return;
    if (!sl_orc_traced(h)) return;
    h->rc--;
    sl_orc_mark_gray(child);
}

static void sl_orc_mark_gray(void *p) {
    sl_hdr *h = sl_hdr_of(p);
    if (h->color != SL_ORC_GRAY) {
        h->color = SL_ORC_GRAY;
        sl_orc_visit_children(p, sl_orc_cb_mark_gray, NULL);
    }
}

static void sl_orc_cb_scan_black(void *child, void *ctx) {
    (void)ctx;
    if (!child) return;
    sl_hdr *h = sl_hdr_of(child);
    if (h->flags & (SL_HDR_ARENA | SL_HDR_SHARED)) return;
    if (!sl_orc_traced(h)) return;
    h->rc++;
    if (h->color != SL_ORC_BLACK)
        sl_orc_scan_black(child);
}

static void sl_orc_scan_black(void *p) {
    sl_hdr *h = sl_hdr_of(p);
    h->color = SL_ORC_BLACK;
    sl_orc_visit_children(p, sl_orc_cb_scan_black, NULL);
}

static void sl_orc_cb_scan(void *child, void *ctx) {
    (void)ctx;
    if (!child) return;
    sl_hdr *h = sl_hdr_of(child);
    if (h->flags & (SL_HDR_ARENA | SL_HDR_SHARED)) return;
    if (!sl_orc_traced(h)) return;
    sl_orc_scan(child);
}

static void sl_orc_scan(void *p) {
    sl_hdr *h = sl_hdr_of(p);
    if (h->color == SL_ORC_GRAY) {
        if (h->rc > 0) {
            sl_orc_scan_black(p);
        } else {
            h->color = SL_ORC_WHITE;
            sl_orc_visit_children(p, sl_orc_cb_scan, NULL);
        }
    }
}

typedef struct sl_orc_gbuf {
    void ***items;
    size_t *len;
    size_t *cap;
} sl_orc_gbuf;

static void sl_orc_cb_collect_white(void *child, void *ctx) {
    sl_orc_gbuf *gb = (sl_orc_gbuf *)ctx;
    if (!child) return;
    sl_hdr *h = sl_hdr_of(child);
    if (h->flags & (SL_HDR_ARENA | SL_HDR_SHARED)) return;
    if (!sl_orc_traced(h)) return;
    sl_orc_collect_white(child, gb->items, gb->len, gb->cap);
}

static void sl_orc_collect_white(void *p, void ***garbage, size_t *glen, size_t *gcap) {
    sl_hdr *h = sl_hdr_of(p);
    if (h->color == SL_ORC_WHITE && !(h->flags & SL_HDR_IN_ROOTS)) {
        h->color = SL_ORC_BLACK;
        if (*glen == *gcap) {
            size_t nc = *gcap ? *gcap * 2 : 32;
            void **ng = (void **)realloc(*garbage, nc * sizeof(void *));
            if (!ng) abort();
            *garbage = ng;
            *gcap = nc;
        }
        (*garbage)[(*glen)++] = p;
        sl_orc_gbuf gb = { garbage, glen, gcap };
        sl_orc_visit_children(p, sl_orc_cb_collect_white, &gb);
    }
}

/* Reclaim any unreachable cycles reachable from the current thread's root buffer. */
SL_API void sl_orc_collect(void) {
    SL_RC_PREEMPT_DISABLE();
    sl_orc_state *st = sl_orc_state_here();
    if (st->len == 0) {
        SL_RC_PREEMPT_ENABLE();
        return;
    }

    /* Snapshot & clear live roots list so drops during reclaim cannot corrupt iteration. */
    void **roots = st->roots;
    size_t n = st->len;
    st->roots = NULL;
    st->len = 0;
    st->cap = 0;

    /* Phase 1: mark_roots */
    size_t kept = 0;
    for (size_t i = 0; i < n; i++) {
        void *p = roots[i];
        sl_hdr *h = sl_hdr_of(p);
        if (h->color == SL_ORC_PURPLE && h->rc > 0 && !(h->flags & SL_HDR_SHARED)) {
            sl_orc_mark_gray(p);
            roots[kept++] = p;
        } else {
            h->flags &= (uint8_t)~SL_HDR_IN_ROOTS;
            if (h->color == SL_ORC_BLACK && h->rc == 0) {
                sl_rc_free_block(p);
            }
        }
    }

    /* Phase 2: scan_roots */
    for (size_t i = 0; i < kept; i++) {
        sl_orc_scan(roots[i]);
    }

    /* Phase 3: collect_roots -> gather all confirmed white cycle members */
    void **garbage = NULL;
    size_t glen = 0, gcap = 0;
    for (size_t i = 0; i < kept; i++) {
        void *p = roots[i];
        sl_hdr *h = sl_hdr_of(p);
        h->flags &= (uint8_t)~SL_HDR_IN_ROOTS;
        sl_orc_collect_white(p, &garbage, &glen, &gcap);
    }
    free(roots);

    /* Release any acyclic children owned by garbage cycle members, then free
     * every garbage cycle member itself without re-entering cyclic drops. */
    for (size_t i = 0; i < glen; i++) {
        sl_hdr *h = sl_hdr_of(garbage[i]);
        /* Dead: a member's drop releasing another member must do nothing.
           rc = 0 alone did not: the release took it to UINT32_MAX, which
           is not zero, so sl_release registered the member as a possible
           root -- into the next collection's buffer -- and the loop below
           freed it. That collection then read freed memory (ASan, in
           stdlib/cache's tests, once list elements were released).
           SL_HDR_ARENA makes retain and release no-ops. */
        h->rc = 0;
        h->flags |= SL_HDR_ARENA;
    }
    for (size_t i = 0; i < glen; i++) {
        void *p = garbage[i];
        sl_hdr *h = sl_hdr_of(p);
        uint16_t tid = h->type_id;
        if (tid < sl_rc_type_count && sl_rc_type_table[tid].drop) {
            sl_rc_type_table[tid].drop(p);
        }
    }
    for (size_t i = 0; i < glen; i++) {
        sl_rc_free_block(garbage[i]);
    }
    free(garbage);
    SL_RC_PREEMPT_ENABLE();
}

/* Take p out of the current buffer: it is about to be shared
 * (sl_mark_shared_deep). Its count is above zero -- a live object is being
 * handed on -- so nothing is freed. If p is not in the buffer (a
 * collection running now holds it in its own snapshot) it is left as it
 * is for that collection, which skips a shared object. */
SL_API void sl_orc_forget_root(void *p) {
    SL_RC_PREEMPT_DISABLE();
    sl_orc_state *st = sl_orc_state_here();
    for (size_t i = st->len; i-- > 0;) {
        if (st->roots[i] == p) {
            st->roots[i] = st->roots[--st->len];
            sl_hdr *h = sl_hdr_of(p);
            h->flags &= (uint8_t)~SL_HDR_IN_ROOTS;
            h->color = SL_ORC_BLACK;
            break;
        }
    }
    SL_RC_PREEMPT_ENABLE();
}

/* Called by sl_release() when a SL_HDR_CYCLIC object's rc is decremented
 * and remains > 0. */
SL_API void sl_orc_register_root(void *p) {
    SL_RC_PREEMPT_DISABLE();
    sl_hdr *h = sl_hdr_of(p);
    if (h->color != SL_ORC_PURPLE) {
        h->color = SL_ORC_PURPLE;
        sl_orc_push_root(p);
    }
    sl_orc_state *st = sl_orc_state_here();
    size_t thresh = st->threshold ? st->threshold : 256;
    if (st->len >= thresh) {
        sl_orc_collect();
    }
    SL_RC_PREEMPT_ENABLE();
}

/* A task that has finished: collect its buffer and free it. Run on the
 * task itself before it is counted finished (the spawn trampoline), and
 * again, a no-op by then, by its worker once it has switched out
 * (sl_worker_after_switch), which also covers a task that panicked. */
SL_API void sl_orc_task_done(void) {
    SL_RC_PREEMPT_DISABLE();
    sl_orc_collect();
    sl_orc_state *st = sl_orc_state_here();
    free(st->roots);
    st->roots = NULL;
    st->len = 0;
    st->cap = 0;
    SL_RC_PREEMPT_ENABLE();
}

SL_API void sl_orc_shutdown_thread(void) {
    SL_RC_PREEMPT_DISABLE();
    sl_orc_collect();
    sl_orc_state *st = sl_orc_state_here();
    free(st->roots);
    st->roots = NULL;
    st->len = 0;
    st->cap = 0;
    SL_RC_PREEMPT_ENABLE();
}
