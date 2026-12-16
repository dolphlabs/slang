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

typedef struct sl_orc_state {
    void **roots;
    size_t len;
    size_t cap;
    size_t threshold;
} sl_orc_state;

static _Thread_local sl_orc_state sl_orc_tls;

static void sl_orc_push_root(void *p) {
    sl_hdr *h = sl_hdr_of(p);
    if (h->flags & SL_HDR_IN_ROOTS) return;
    h->flags |= SL_HDR_IN_ROOTS;
    if (sl_orc_tls.len == sl_orc_tls.cap) {
        size_t ncap = sl_orc_tls.cap ? sl_orc_tls.cap * 2 : 64;
        void **nr = (void **)realloc(sl_orc_tls.roots, ncap * sizeof(void *));
        if (!nr) abort();
        sl_orc_tls.roots = nr;
        sl_orc_tls.cap = ncap;
    }
    sl_orc_tls.roots[sl_orc_tls.len++] = p;
}

/* Forward declarations for Bacon-Rajan 3 phases */
static void sl_orc_mark_gray(void *p);
static void sl_orc_scan(void *p);
static void sl_orc_scan_black(void *p);
static void sl_orc_collect_white(void *p, void ***garbage, size_t *glen, size_t *gcap);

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
    if (!(h->flags & SL_HDR_CYCLIC)) return;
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
    if (!(h->flags & SL_HDR_CYCLIC)) return;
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
    if (!(h->flags & SL_HDR_CYCLIC)) return;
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
    if (!(h->flags & SL_HDR_CYCLIC)) return;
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
    if (sl_orc_tls.len == 0) return;

    /* Snapshot & clear live roots list so drops during reclaim cannot corrupt iteration. */
    void **roots = sl_orc_tls.roots;
    size_t n = sl_orc_tls.len;
    sl_orc_tls.roots = NULL;
    sl_orc_tls.len = 0;
    sl_orc_tls.cap = 0;

    /* Phase 1: mark_roots */
    size_t kept = 0;
    for (size_t i = 0; i < n; i++) {
        void *p = roots[i];
        sl_hdr *h = sl_hdr_of(p);
        if (h->color == SL_ORC_PURPLE && h->rc > 0) {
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
        h->rc = 0; /* mark dead so any cyclic back-edge won't double-destroy */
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
}

/* Called by sl_release() when a SL_HDR_CYCLIC object's rc is decremented
 * and remains > 0. */
SL_API void sl_orc_register_root(void *p) {
    sl_hdr *h = sl_hdr_of(p);
    if (h->color != SL_ORC_PURPLE) {
        h->color = SL_ORC_PURPLE;
        sl_orc_push_root(p);
    }
    size_t thresh = sl_orc_tls.threshold ? sl_orc_tls.threshold : 256;
    if (sl_orc_tls.len >= thresh) {
        sl_orc_collect();
    }
}

SL_API void sl_orc_shutdown_thread(void) {
    sl_orc_collect();
    free(sl_orc_tls.roots);
    sl_orc_tls.roots = NULL;
    sl_orc_tls.len = 0;
    sl_orc_tls.cap = 0;
}
