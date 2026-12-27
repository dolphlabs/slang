/* Slang Tier 3 Per-Task ORC Cycle Collector (Bacon-Rajan Trial Deletion).
 *
 * ONLY invoked for objects whose type is in a compile-time recursive type SCC
 * (SL_HDR_CYCLIC flag set). Acyclic types (99%+ of backend structs) NEVER
 * touch this code.
 *
 * Thread-local root buffer: zero global locks, zero stop-the-world pauses.
 *
 * It skips objects tasks share: their cycles are sl_scc.c's.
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

/* The root-buffer size that triggers a collection, and the bounds the
   adaptive trigger moves between (sl_orc_collect). */
#define SL_ORC_MIN_THRESHOLD 256
#define SL_ORC_MAX_THRESHOLD ((size_t)1 << 30)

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

/* Bacon-Rajan's three phases, each a walk over the objects reachable from
 * the buffered roots. The walks keep their own work stack (sl_orc_work)
 * rather than recursing: one C frame per object put a million-entry linked
 * list a million frames deep in every collection. */
typedef struct sl_orc_work {
    void **items;
    size_t len, cap;
    size_t touched; /* objects expanded by mark_gray: the walk's size */
} sl_orc_work;

static void sl_orc_work_push(sl_orc_work *w, void *p) {
    if (w->len == w->cap) {
        size_t nc = w->cap ? w->cap * 2 : 256;
        void **ni = (void **)realloc(w->items, nc * sizeof(void *));
        if (!ni) abort();
        w->items = ni;
        w->cap = nc;
    }
    w->items[w->len++] = p;
}

/* Whether a child takes part in trial deletion: an object of a cyclic
 * type, or a list or map (which may hold one; see sl_visit_arr). */
static inline int sl_orc_traced(const sl_hdr *h) {
    return (h->flags & SL_HDR_CYCLIC) || h->type_id == SL_TID_ARR ||
           h->type_id == SL_TID_MAP;
}

/* A child the walks look at: present, counted (not arena, not shared --
 * a shared object is never trial-deleted), and traced. The one empty bytes
 * has no header to read. */
static inline sl_hdr *sl_orc_child(void *child) {
    if (!child || child == sl_rc_static_empty_bytes) return NULL;
    sl_hdr *h = sl_hdr_of(child);
    if (h->flags & (SL_HDR_ARENA | SL_HDR_SHARED)) return NULL;
    if (!sl_orc_traced(h)) return NULL;
    return h;
}

static void sl_orc_visit_children(void *p, void (*cb)(void *, void *), void *ctx) {
    sl_hdr *h = sl_hdr_of(p);
    uint16_t tid = h->type_id;
    if (tid < sl_rc_type_count && sl_rc_type_table[tid].visit) {
        sl_rc_type_table[tid].visit(p, cb, ctx);
    }
}

/* mark_gray: take out every internal reference -- each edge from a gray
 * object decrements its target once -- coloring what it reaches gray. */
static void sl_orc_cb_mark_gray(void *child, void *ctx) {
    sl_hdr *h = sl_orc_child(child);
    if (!h) return;
    h->rc--;
    if (h->color != SL_ORC_GRAY) {
        h->color = SL_ORC_GRAY;
        sl_orc_work_push((sl_orc_work *)ctx, child);
    }
}

static void sl_orc_mark_gray(void *p, sl_orc_work *w) {
    sl_hdr *h = sl_hdr_of(p);
    if (h->color == SL_ORC_GRAY) return;
    h->color = SL_ORC_GRAY;
    sl_orc_work_push(w, p);
    while (w->len) {
        void *q = w->items[--w->len];
        w->touched++;
        sl_orc_visit_children(q, sl_orc_cb_mark_gray, w);
    }
}

/* scan_black: an object still referenced from outside is live, and so is
 * all it reaches: restore the counts mark_gray took and color it black. */
static void sl_orc_cb_scan_black(void *child, void *ctx) {
    sl_hdr *h = sl_orc_child(child);
    if (!h) return;
    h->rc++;
    if (h->color != SL_ORC_BLACK) {
        h->color = SL_ORC_BLACK;
        sl_orc_work_push((sl_orc_work *)ctx, child);
    }
}

static void sl_orc_scan_black(void *p, sl_orc_work *w) {
    sl_hdr_of(p)->color = SL_ORC_BLACK;
    size_t base = w->len;
    sl_orc_work_push(w, p);
    while (w->len > base) {
        void *q = w->items[--w->len];
        sl_orc_visit_children(q, sl_orc_cb_scan_black, w);
    }
}

/* scan: a gray object whose count is still above zero is referenced from
 * outside (scan_black); one at zero is, so far, garbage (white), and its
 * children are scanned in turn. The scan stack sits above any scan_black
 * work on the same buffer, which scan_black pops back to its own base. */
static void sl_orc_cb_scan(void *child, void *ctx) {
    if (sl_orc_child(child))
        sl_orc_work_push((sl_orc_work *)ctx, child);
}

static void sl_orc_scan(void *p, sl_orc_work *w) {
    sl_orc_work_push(w, p);
    while (w->len) {
        void *q = w->items[--w->len];
        sl_hdr *h = sl_hdr_of(q);
        if (h->color != SL_ORC_GRAY) continue;
        if (h->rc > 0) {
            sl_orc_scan_black(q, w);
        } else {
            h->color = SL_ORC_WHITE;
            sl_orc_visit_children(q, sl_orc_cb_scan, w);
        }
    }
}

/* collect_white: gather the white objects -- the garbage -- coloring each
 * black so it is taken once. A root still in the buffer is left for its
 * own turn. */
typedef struct sl_orc_gbuf {
    sl_orc_work *w;
    sl_orc_work *garbage;
} sl_orc_gbuf;

static void sl_orc_take_white(void *p, sl_orc_gbuf *gb) {
    sl_hdr *h = sl_hdr_of(p);
    if (h->color == SL_ORC_WHITE && !(h->flags & SL_HDR_IN_ROOTS)) {
        h->color = SL_ORC_BLACK;
        sl_orc_work_push(gb->garbage, p);
        sl_orc_work_push(gb->w, p);
    }
}

static void sl_orc_cb_collect_white(void *child, void *ctx) {
    if (sl_orc_child(child))
        sl_orc_take_white(child, (sl_orc_gbuf *)ctx);
}

static void sl_orc_collect_white(void *p, sl_orc_gbuf *gb) {
    sl_orc_take_white(p, gb);
    while (gb->w->len) {
        void *q = gb->w->items[--gb->w->len];
        sl_orc_visit_children(q, sl_orc_cb_collect_white, gb);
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
    sl_orc_work w = {0};
    size_t kept = 0;
    for (size_t i = 0; i < n; i++) {
        void *p = roots[i];
        sl_hdr *h = sl_hdr_of(p);
        if (h->color == SL_ORC_PURPLE && h->rc > 0 && !(h->flags & SL_HDR_SHARED)) {
            sl_orc_mark_gray(p, &w);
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
        sl_orc_scan(roots[i], &w);
    }

    /* Phase 3: collect_roots -> gather all confirmed white cycle members */
    sl_orc_work gw = {0};
    sl_orc_gbuf gb = { &w, &gw };
    for (size_t i = 0; i < kept; i++) {
        void *p = roots[i];
        sl_hdr *h = sl_hdr_of(p);
        h->flags &= (uint8_t)~SL_HDR_IN_ROOTS;
        sl_orc_collect_white(p, &gb);
    }
    free(roots);
    free(w.items);
    void **garbage = gw.items;
    size_t glen = gw.len;

    /* How many roots the next collection waits for. Each collection walks
       everything the roots reach, so a fixed trigger rescans a large live
       cyclic graph (an LRU list of a million entries) every 256 roots:
       quadratic in the graph's size. A collection that freed less than half
       of what it touched raises the trigger by half, one that freed more
       lowers it by a third, never below SL_ORC_MIN_THRESHOLD -- Nim's ORC
       does the same. Raising it holds more of what is garbage for longer,
       but a collection needs half the trigger in roots still alive
       (sl_orc_buffer_full), so it stays within a few times the objects
       there are. */
    {
        size_t t = st->threshold ? st->threshold : SL_ORC_MIN_THRESHOLD;
        if (glen * 2 >= w.touched) {
            t = t / 3 * 2;
            if (t < SL_ORC_MIN_THRESHOLD) t = SL_ORC_MIN_THRESHOLD;
        } else if (t < SL_ORC_MAX_THRESHOLD) {
            t = t + t / 2;
        }
        st->threshold = t;
    }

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

/* The buffer has reached the trigger. Most roots are usually objects that
 * died soon after: their blocks wait here to be freed (sl_rc_destroy), and
 * say nothing about cycles. Those are freed first, and a collection runs
 * only if enough others are left. Counting the dead raised the trigger for
 * ever in a task that kept some linked objects alive and made short-lived
 * ones: 30 million of them held 790 MB. */
static void sl_orc_buffer_full(sl_orc_state *st, size_t thresh) {
    size_t kept = 0;
    for (size_t i = 0; i < st->len; i++) {
        void *p = st->roots[i];
        sl_hdr *h = sl_hdr_of(p);
        if (h->color == SL_ORC_PURPLE && h->rc > 0 && !(h->flags & SL_HDR_SHARED)) {
            st->roots[kept++] = p;
        } else {
            h->flags &= (uint8_t)~SL_HDR_IN_ROOTS;
            if (h->color == SL_ORC_BLACK && h->rc == 0)
                sl_rc_free_block(p);
        }
    }
    st->len = kept;
    if (kept >= thresh / 2) {
        sl_orc_collect();
    } else if (kept < thresh / 8) {
        size_t t = thresh / 3 * 2;
        st->threshold = t < SL_ORC_MIN_THRESHOLD ? SL_ORC_MIN_THRESHOLD : t;
    }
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
    size_t thresh = st->threshold ? st->threshold : SL_ORC_MIN_THRESHOLD;
    if (st->len >= thresh)
        sl_orc_buffer_full(st, thresh);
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
