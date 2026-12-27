/* The collector of shared cycles: reference cycles among objects that tasks
 * share, which the per-task collector (sl_orc.c) skips. It runs beside the
 * program and never stops it. shared-cycles-design.md has the whole
 * argument; in short:
 *
 * A group of objects nothing outside refers to cannot change, so it can be
 * judged while everything runs, given a way to tell that nothing let go of
 * a reference meanwhile. The mark in the count word (SL_RC_MARK) is that:
 * the collector sets it as it takes an object, and every release clears it.
 *
 *   take   each suspect -- an object a release left alive -- gets one
 *          reference of the collector's own, and the mark
 *   walk   copy out what each object taken refers to, under the guard its
 *          stores use, taking every object found
 *   judge  one whose mark is gone, or whose count is not the edges found
 *          into it plus the collector's own, is referred to from outside;
 *          so is all it reaches; the rest is garbage
 *   free   the garbage, and let go of the others
 *
 * Off unless SLANG_SHARED_CYCLES=1. SLANG_SHARED_CYCLES_AT=n collects every
 * n suspects however little that frees, for the tests that want collections
 * running all the time. */

#ifndef SL_MEM_H
#include "sl_mem.h"
#endif

#define SL_SCC_STRIPES 8
#define SL_SCC_MIN_THRESHOLD 256
#define SL_SCC_MAX_THRESHOLD ((size_t)1 << 30)
/* How much of a list, a map or a queue is copied before its guard is let
   go: a store into it waits that long at most. */
#define SL_SCC_SLICE_SLOTS 4096
#define SL_SCC_SLICE_BYTES 65536

/* The suspects waiting for the next collection. An object is on one list
 * at most once (SL_RC_BUFFERED), and its block is not freed while it is. */
static struct sl_scc_buf {
    _Alignas(64) uint32_t held; /* a spin lock, as the guards are */
    void **items;
    size_t len, cap;
} sl_scc_bufs[SL_SCC_STRIPES];
static size_t sl_scc_waiting;                             /* in all of them */
static size_t sl_scc_threshold = SL_SCC_MIN_THRESHOLD;
static int sl_scc_fixed; /* the threshold was given, and stays */

/* Suspects off those lists, still alive when they were looked at, that no
 * collection has taken yet. Under sl_scc_run_mu. */
static struct {
    void **items;
    size_t len, cap;
} sl_scc_kept;

static pthread_mutex_t sl_scc_wake_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t sl_scc_wake = PTHREAD_COND_INITIALIZER;
static int sl_scc_asked; /* under sl_scc_wake_mu; read without it as a hint */

static pthread_mutex_t sl_scc_run_mu = PTHREAD_MUTEX_INITIALIZER;
static unsigned long long sl_scc_runs, sl_scc_freed; /* under sl_scc_run_mu */

/* A release left p, a traced shared object, alive: its last reference from
 * outside a cycle may have been that one. Called by the release that set
 * SL_RC_BUFFERED on it, which is what keeps p's block here. */
SL_API void sl_scc_suspect(void *p) {
    struct sl_scc_buf *b =
        &sl_scc_bufs[(((uintptr_t)p >> 4) ^ ((uintptr_t)p >> 11)) % SL_SCC_STRIPES];
    SL_RC_PREEMPT_DISABLE();
    sl_guard_spin(&b->held);
    if (b->len == b->cap) {
        size_t nc = b->cap ? b->cap * 2 : 64;
        void **ni = (void **)realloc(b->items, nc * sizeof(void *));
        if (!ni) abort();
        b->items = ni;
        b->cap = nc;
    }
    b->items[b->len++] = p;
    __atomic_store_n(&b->held, 0, __ATOMIC_RELEASE);
    size_t n = __atomic_add_fetch(&sl_scc_waiting, 1, __ATOMIC_RELAXED);
    if (n >= __atomic_load_n(&sl_scc_threshold, __ATOMIC_RELAXED) &&
        !__atomic_load_n(&sl_scc_asked, __ATOMIC_RELAXED)) {
        pthread_mutex_lock(&sl_scc_wake_mu);
        __atomic_store_n(&sl_scc_asked, 1, __ATOMIC_RELAXED);
        pthread_cond_signal(&sl_scc_wake);
        pthread_mutex_unlock(&sl_scc_wake_mu);
    }
    SL_RC_PREEMPT_ENABLE();
}

/* ---- One collection ---------------------------------------------------- */

typedef struct {
    void *p;
    uint32_t in;    /* edges found into it */
    uint32_t live;
    size_t from, n; /* its own edges: indices of nodes, in sl_scc.edges */
} sl_scc_node;

/* What a collection has found so far. Only the thread holding
 * sl_scc_run_mu uses it. */
static struct {
    sl_scc_node *nodes;
    size_t len, cap;
    uint32_t *edges;
    size_t nedges, ecap;
    uint32_t *index; /* node number + 1 by address, open addressing */
    size_t icap;
} sl_scc;

static void *sl_scc_grow(void *p, size_t *cap, size_t need, size_t esz) {
    if (need <= *cap)
        return p;
    size_t nc = *cap ? *cap : 1024;
    while (nc < need)
        nc *= 2;
    p = realloc(p, nc * esz);
    if (!p) abort();
    *cap = nc;
    return p;
}

static size_t sl_scc_slot(void *p) {
    uint64_t h = (uint64_t)(uintptr_t)p >> 4;
    h *= 0x9E3779B97F4A7C15ull;
    size_t i = (size_t)(h >> 20) & (sl_scc.icap - 1);
    while (sl_scc.index[i] && sl_scc.nodes[sl_scc.index[i] - 1].p != p)
        i = (i + 1) & (sl_scc.icap - 1);
    return i;
}

/* Room for `more` new nodes and edges, made before a guard is taken so that
 * a store waiting for it does not wait for malloc too. */
static void sl_scc_room(size_t more) {
    sl_scc.nodes = (sl_scc_node *)sl_scc_grow(sl_scc.nodes, &sl_scc.cap,
                                              sl_scc.len + more, sizeof(sl_scc_node));
    sl_scc.edges = (uint32_t *)sl_scc_grow(sl_scc.edges, &sl_scc.ecap,
                                           sl_scc.nedges + more, sizeof(uint32_t));
    if ((sl_scc.len + more) * 2 > sl_scc.icap) {
        size_t nc = sl_scc.icap ? sl_scc.icap : 4096;
        while (nc < (sl_scc.len + more) * 2)
            nc *= 2;
        free(sl_scc.index);
        sl_scc.index = (uint32_t *)calloc(nc, sizeof(uint32_t));
        if (!sl_scc.index) abort();
        sl_scc.icap = nc;
        for (size_t i = 0; i < sl_scc.len; i++)
            sl_scc.index[sl_scc_slot(sl_scc.nodes[i].p)] = (uint32_t)(i + 1);
    }
}

static uint32_t sl_scc_add(void *p) {
    sl_scc_node *n = &sl_scc.nodes[sl_scc.len++];
    n->p = p;
    n->in = n->live = 0;
    n->from = n->n = 0;
    sl_scc.index[sl_scc_slot(p)] = (uint32_t)sl_scc.len;
    return (uint32_t)(sl_scc.len - 1);
}

/* A suspect that has died is off the list for good. Its block is freed here
 * if its destruction is over (SL_RC_DONE), and otherwise by the thread still
 * at it, which finds BUFFERED gone. Returns 0 if p is alive. */
static int sl_scc_drop_dead(void *p) {
    uint32_t *rc = sl_rc_shared_count(sl_hdr_of(p));
    uint32_t old = __atomic_load_n(rc, __ATOMIC_ACQUIRE);
    if (old & SL_RC_COUNT)
        return 0; /* it may die any moment; the next look finds it */
    old = __atomic_fetch_and(rc, ~SL_RC_BUFFERED, __ATOMIC_ACQ_REL);
    if (old & SL_RC_DONE)
        sl_rc_free_block(p);
    return 1;
}

/* A suspect goes off the list, and is taken unless it has died. */
static void sl_scc_take_suspect(void *p) {
    uint32_t *rc = sl_rc_shared_count(sl_hdr_of(p));
    uint32_t old = __atomic_load_n(rc, __ATOMIC_ACQUIRE), now;
    do {
        now = old & ~SL_RC_BUFFERED;
        if (old & SL_RC_COUNT)
            now = (now + 1) | SL_RC_MARK;
    } while (!__atomic_compare_exchange_n(rc, &old, now, 1, __ATOMIC_ACQ_REL,
                                          __ATOMIC_ACQUIRE));
    if (old & SL_RC_COUNT) {
        sl_scc_room(1);
        sl_scc_add(p);
    } else if (old & SL_RC_DONE) {
        sl_rc_free_block(p);
    }
}

/* A reference found in an object being copied, under that object's guard:
 * the slot's own reference keeps the child alive until the collector has
 * one. */
static void sl_scc_edge(void *child, void *ctx) {
    (void)ctx;
    if (child == sl_rc_static_empty_bytes) /* it has no header */
        return;
    sl_hdr *h = sl_hdr_of(child);
    if ((h->flags & (SL_HDR_SHARED | SL_HDR_TRACED | SL_HDR_ARENA)) !=
        (SL_HDR_SHARED | SL_HDR_TRACED))
        return;
    sl_scc_room(1);
    uint32_t i = sl_scc.index[sl_scc_slot(child)];
    if (i) {
        i--;
    } else {
        uint32_t *rc = sl_rc_shared_count(h);
        uint32_t old = __atomic_load_n(rc, __ATOMIC_RELAXED);
        while (!__atomic_compare_exchange_n(rc, &old, (old + 1) | SL_RC_MARK, 1,
                                            __ATOMIC_ACQ_REL, __ATOMIC_RELAXED))
            ;
        i = sl_scc_add(child);
    }
    sl_scc.nodes[i].in++;
    sl_scc.edges[sl_scc.nedges++] = i;
}

/* Every guard a store into a range of memory could be holding. The
 * collector alone holds more than one, and a store holding one never waits
 * for another, so the order does not matter. */
typedef struct {
    uint64_t held[(SL_GUARD_LOCKS + 63) / 64];
} sl_scc_guards;

static void sl_scc_guard(sl_scc_guards *g, const void *addr, size_t len) {
    uintptr_t pg = (uintptr_t)addr >> 12;
    uintptr_t last = ((uintptr_t)addr + (len ? len - 1 : 0)) >> 12;
    for (; pg <= last; pg++) {
        uint32_t i = sl_guard_index(pg << 12);
        if (g->held[i / 64] >> (i % 64) & 1)
            continue;
        g->held[i / 64] |= 1ull << (i % 64);
        sl_guard_spin(&sl_guards[i].held);
    }
}

static void sl_scc_unguard(sl_scc_guards *g) {
    for (uint32_t i = 0; i < SL_GUARD_LOCKS; i++)
        if (g->held[i / 64] >> (i % 64) & 1)
            __atomic_store_n(&sl_guards[i].held, 0, __ATOMIC_RELEASE);
    memset(g, 0, sizeof *g);
}

static int sl_scc_marked(void *p) {
    return (__atomic_load_n(sl_rc_shared_count(sl_hdr_of(p)), __ATOMIC_ACQUIRE) &
            SL_RC_MARK) != 0;
}

static long long sl_scc_slice(long long from, long long end, size_t sz) {
    long long n = sz ? (long long)(SL_SCC_SLICE_BYTES / sz) : SL_SCC_SLICE_SLOTS;
    if (n > SL_SCC_SLICE_SLOTS) n = SL_SCC_SLICE_SLOTS;
    if (n < 1) n = 1;
    return end - from > n ? from + n : end;
}

/* The containers are copied a slice at a time. Whatever moves elements
 * between slots clears the container's own mark, so a container whose mark
 * is still set when it is judged was copied as it stands, each element
 * once; one whose mark is gone is live, and copying more of it is wasted. */
static void sl_scc_copy_arr(sl_arr *a) {
    sl_scc_guards g = {0};
    for (long long i = 0, end;; i = end) {
        sl_scc_room(SL_SCC_SLICE_SLOTS);
        sl_scc_guard(&g, a, sizeof *a);
        end = sl_scc_slice(i, a->len, a->esz);
        if (i >= a->len || !a->data || !sl_scc_marked(a))
            break;
        sl_scc_guard(&g, a->data + (size_t)i * a->esz, (size_t)(end - i) * a->esz);
        for (long long k = i; k < end; k++)
            sl_slot_visit(a->elem_is_ptr, a->esz, a->data + (size_t)k * a->esz,
                          sl_scc_edge, NULL);
        sl_scc_unguard(&g);
    }
    sl_scc_unguard(&g);
}

static void sl_scc_copy_map(sl_map *m) {
    sl_scc_guards g = {0};
    for (long long i = 0, end;; i = end) {
        sl_scc_room(SL_SCC_SLICE_SLOTS);
        sl_scc_guard(&g, m, sizeof *m);
        end = sl_scc_slice(i, m->cap, m->ksz + m->vsz);
        if (i >= m->cap || !sl_scc_marked(m))
            break;
        sl_scc_guard(&g, m->keys + (size_t)i * m->ksz, (size_t)(end - i) * m->ksz);
        sl_scc_guard(&g, m->vals + (size_t)i * m->vsz, (size_t)(end - i) * m->vsz);
        for (long long k = i; k < end; k++) {
            if (!m->state[k])
                continue;
            if (sl_slot_has_rc(m->key_is_ptr, m->ksz))
                sl_slot_visit(m->key_is_ptr, m->ksz, m->keys + (size_t)k * m->ksz,
                              sl_scc_edge, NULL);
            if (sl_slot_has_rc(m->val_is_ptr, m->vsz))
                sl_slot_visit(m->val_is_ptr, m->vsz, m->vals + (size_t)k * m->vsz,
                              sl_scc_edge, NULL);
        }
        sl_scc_unguard(&g);
    }
    sl_scc_unguard(&g);
}

/* A channel's guard is the lock its sends and receives take. */
static void sl_scc_copy_chan(sl_chan *c) {
    for (int i = 0, end = 0;; i = end) {
        sl_scc_room(SL_SCC_SLICE_SLOTS);
        pthread_mutex_lock(&c->mu);
        end = (int)sl_scc_slice(i, c->count, c->elemsz);
        int more = i < c->count && sl_scc_marked(c);
        for (int k = i; more && k < end; k++)
            sl_slot_visit(c->elem_is_ptr, c->elemsz,
                          c->buf + (size_t)((c->head + k) % c->cap) * c->elemsz,
                          sl_scc_edge, NULL);
        pthread_mutex_unlock(&c->mu);
        if (!more)
            break;
    }
}

static void sl_scc_copy_join(sl_join *j) {
    if (j->inline_only)
        return;
    pthread_mutex_lock(&j->mu);
    if (j->done && !j->panicked && j->val)
        sl_slot_visit(j->val_is_ptr, j->valsz, j->val, sl_scc_edge, NULL);
    pthread_mutex_unlock(&j->mu);
}

static void sl_scc_copy(void *p) {
    uint16_t tid = sl_hdr_of(p)->type_id;
    switch (tid) {
    case SL_TID_ARR:  sl_scc_copy_arr((sl_arr *)p); return;
    case SL_TID_MAP:  sl_scc_copy_map((sl_map *)p); return;
    case SL_TID_CHAN: sl_scc_copy_chan((sl_chan *)p); return;
    case SL_TID_JOIN: sl_scc_copy_join((sl_join *)p); return;
    }
    if (tid >= sl_rc_type_count || !sl_rc_type_table[tid].visit)
        return;
    sl_scc_guards g = {0};
    sl_scc_room(256);
    sl_scc_guard(&g, p, sl_rc_type_table[tid].size);
    sl_rc_type_table[tid].visit(p, sl_scc_edge, NULL);
    sl_scc_unguard(&g);
}

/* Garbage: nothing outside refers to any of it, so nothing can. As the
 * per-task collector does, the members' counts are made inert, each is
 * dropped, and only then are the blocks freed. */
static void sl_scc_free_garbage(void) {
    for (size_t i = 0; i < sl_scc.len; i++)
        if (!sl_scc.nodes[i].live)
            sl_hdr_of(sl_scc.nodes[i].p)->flags |= SL_HDR_ARENA;
    for (size_t i = 0; i < sl_scc.len; i++) {
        void *p = sl_scc.nodes[i].p;
        if (sl_scc.nodes[i].live)
            continue;
        uint16_t tid = sl_hdr_of(p)->type_id;
        if (tid < sl_rc_type_count && sl_rc_type_table[tid].drop)
            sl_rc_type_table[tid].drop(p);
        sl_scc_freed++;
    }
    for (size_t i = 0; i < sl_scc.len; i++) {
        if (sl_scc.nodes[i].live)
            continue;
        /* A member can be on a suspect list again, from a release before it
           was taken: the collection that finds it there frees the block. */
        void *p = sl_scc.nodes[i].p;
        uint32_t *rc = sl_rc_shared_count(sl_hdr_of(p));
        if (__atomic_load_n(rc, __ATOMIC_ACQUIRE) & SL_RC_BUFFERED)
            __atomic_store_n(rc, SL_RC_BUFFERED | SL_RC_DONE, __ATOMIC_RELEASE);
        else
            sl_rc_free_block(p);
    }
}

/* The collector's own reference to a live object goes. It is not a suspect
 * for that: if the program let go of its last one meanwhile, that release
 * made it one. */
static void sl_scc_let_go(void *p) {
    uint32_t *rc = sl_rc_shared_count(sl_hdr_of(p));
    uint32_t old = __atomic_load_n(rc, __ATOMIC_RELAXED);
    while (!__atomic_compare_exchange_n(rc, &old, (old & ~SL_RC_MARK) - 1, 1,
                                        __ATOMIC_ACQ_REL, __ATOMIC_RELAXED))
        ;
    if ((old & SL_RC_COUNT) == 1)
        sl_rc_destroy(p);
}

/* Empty the lists into sl_scc_kept, leaving out the suspects that have
 * died. Most do, moments after they became suspects; their blocks wait on
 * the list to be freed, and say nothing about cycles. */
static void sl_scc_sweep(void) {
    for (int s = 0; s < SL_SCC_STRIPES; s++) {
        struct sl_scc_buf *b = &sl_scc_bufs[s];
        SL_RC_PREEMPT_DISABLE();
        sl_guard_spin(&b->held);
        void **items = b->items;
        size_t n = b->len;
        b->items = NULL;
        b->len = b->cap = 0;
        __atomic_store_n(&b->held, 0, __ATOMIC_RELEASE);
        SL_RC_PREEMPT_ENABLE();
        if (!n)
            continue;
        __atomic_fetch_sub(&sl_scc_waiting, n, __ATOMIC_RELAXED);
        sl_scc_kept.items = (void **)sl_scc_grow(sl_scc_kept.items, &sl_scc_kept.cap,
                                                 sl_scc_kept.len + n, sizeof(void *));
        memcpy(sl_scc_kept.items + sl_scc_kept.len, items, n * sizeof(void *));
        sl_scc_kept.len += n;
        free(items);
    }
    size_t kept = 0;
    for (size_t i = 0; i < sl_scc_kept.len; i++) {
        void *p = sl_scc_kept.items[i];
        if (!sl_scc_drop_dead(p))
            sl_scc_kept.items[kept++] = p;
    }
    sl_scc_kept.len = kept;
}

static void sl_scc_set_threshold(size_t t) {
    if (sl_scc_fixed)
        return;
    if (t < SL_SCC_MIN_THRESHOLD) t = SL_SCC_MIN_THRESHOLD;
    if (t > SL_SCC_MAX_THRESHOLD) t = SL_SCC_MAX_THRESHOLD;
    __atomic_store_n(&sl_scc_threshold, t, __ATOMIC_RELAXED);
}

/* Collect once. Returns how many suspects there were. */
static size_t sl_scc_collect_locked(void) {
    sl_scc_sweep();
    size_t nsus = sl_scc_kept.len;
    sl_scc.len = sl_scc.nedges = 0;
    if (sl_scc.index)
        memset(sl_scc.index, 0, sl_scc.icap * sizeof(uint32_t));
    sl_scc_kept.len = 0;
    for (size_t i = 0; i < nsus; i++)
        sl_scc_take_suspect(sl_scc_kept.items[i]);
    if (!nsus)
        return 0;
    sl_scc_runs++;

    for (size_t i = 0; i < sl_scc.len; i++) {
        size_t from = sl_scc.nedges;
        SL_RC_PREEMPT_DISABLE();
        sl_scc_copy(sl_scc.nodes[i].p);
        SL_RC_PREEMPT_ENABLE();
        sl_scc.nodes[i].from = from;
        sl_scc.nodes[i].n = sl_scc.nedges - from;
    }

    /* Everything is copied: from here on, a count that is still marked and
       still exactly the edges found (and the collector's one) has had no
       other reference since. */
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    uint32_t *work = (uint32_t *)malloc((sl_scc.len + 1) * sizeof(uint32_t));
    if (!work) abort();
    size_t nw = 0, nlive = 0;
    for (size_t i = 0; i < sl_scc.len; i++) {
        sl_scc_node *n = &sl_scc.nodes[i];
        uint32_t w = __atomic_load_n(sl_rc_shared_count(sl_hdr_of(n->p)),
                                     __ATOMIC_ACQUIRE);
        if (!(w & SL_RC_MARK) || (w & SL_RC_COUNT) != n->in + 1) {
            n->live = 1;
            work[nw++] = (uint32_t)i;
        }
    }
    while (nw) {
        sl_scc_node *n = &sl_scc.nodes[work[--nw]];
        nlive++;
        for (size_t e = n->from; e < n->from + n->n; e++) {
            sl_scc_node *c = &sl_scc.nodes[sl_scc.edges[e]];
            if (!c->live) {
                c->live = 1;
                work[nw++] = sl_scc.edges[e];
            }
        }
    }
    free(work);

    sl_scc_free_garbage();
    for (size_t i = 0; i < sl_scc.len; i++)
        if (sl_scc.nodes[i].live)
            sl_scc_let_go(sl_scc.nodes[i].p);

    /* When to run next, as the per-task collector decides it
       (sl_orc_collect): later when most of what was walked was alive. A
       collection needs half the threshold in suspects still alive
       (sl_scc_thread), so it stays within a few times the objects there
       are. */
    size_t t = sl_scc_threshold;
    sl_scc_set_threshold((sl_scc.len - nlive) * 2 >= sl_scc.len ? t / 3 * 2
                                                                : t + t / 2);

    /* Tables sized for a huge graph are not kept for small ones. They are
       kept for another like it: unmapping and mapping them again every time
       holds up the page faults of every other thread. */
    if (sl_scc.cap > 65536 && sl_scc.len < sl_scc.cap / 8) {
        free(sl_scc.nodes);
        free(sl_scc.edges);
        free(sl_scc.index);
        memset(&sl_scc, 0, sizeof sl_scc);
    }
    if (sl_scc_kept.cap > 65536 && nsus < sl_scc_kept.cap / 8) {
        free(sl_scc_kept.items);
        memset(&sl_scc_kept, 0, sizeof sl_scc_kept);
    }
    return nsus;
}

static void *sl_scc_thread(void *arg) {
    (void)arg;
    sl_rt_register_thread();
    pthread_mutex_lock(&sl_scc_wake_mu);
    for (;;) {
        while (!sl_scc_asked && !SL_LIB_ENDING())
            pthread_cond_wait(&sl_scc_wake, &sl_scc_wake_mu);
        if (SL_LIB_ENDING())
            break;
        pthread_mutex_unlock(&sl_scc_wake_mu);
        pthread_mutex_lock(&sl_scc_run_mu);
        sl_scc_sweep();
        size_t t = sl_scc_threshold;
        if (sl_scc_fixed || sl_scc_kept.len >= t / 2)
            sl_scc_collect_locked();
        else if (sl_scc_kept.len < t / 8)
            sl_scc_set_threshold(t / 3 * 2);
        pthread_mutex_unlock(&sl_scc_run_mu);
        pthread_mutex_lock(&sl_scc_wake_mu);
        __atomic_store_n(&sl_scc_asked,
                         __atomic_load_n(&sl_scc_waiting, __ATOMIC_RELAXED) >=
                             sl_scc_threshold,
                         __ATOMIC_RELAXED);
    }
    pthread_mutex_unlock(&sl_scc_wake_mu);
    sl_rt_unregister_thread();
    return NULL;
}

/* Collect until nothing more comes of it: at the end of a --mem-verify run
 * and when a library stops. Freeing one cycle can leave another a suspect. */
SL_API void sl_scc_drain(void) {
    if (!sl_scc_on)
        return;
    sl_rt_register_thread(); /* a library is stopped by its host */
    sl_rt_preempt_disable();
    pthread_mutex_lock(&sl_scc_run_mu);
    for (int i = 0; i < 100 && sl_scc_collect_locked(); i++)
        ;
    pthread_mutex_unlock(&sl_scc_run_mu);
    sl_rt_preempt_enable();
}

/* Before any task runs (sl_pool_start). */
static void sl_scc_start(void) {
    const char *e = getenv("SLANG_SHARED_CYCLES");
    if (!SL_ANY_TRACED || !e || strcmp(e, "1") != 0)
        return;
    const char *at = getenv("SLANG_SHARED_CYCLES_AT");
    if (at && atol(at) > 0) {
        sl_scc_threshold = (size_t)atol(at);
        sl_scc_fixed = 1;
    }
    pthread_t th;
    if (sl_rt_thread_spawn(&th, sl_scc_thread, NULL) != 0) {
        fprintf(stderr, "slang: failed to start the cycle collector\n");
        exit(1);
    }
    SL_LIB_TRACK(th);
    sl_scc_on = 1;
}

#ifdef SL_LIB
/* The library is stopping (sl_lib_ending is set): the thread is told, and
 * joined with the others. */
static void sl_scc_wake_to_end(void) {
    pthread_mutex_lock(&sl_scc_wake_mu);
    pthread_cond_signal(&sl_scc_wake);
    pthread_mutex_unlock(&sl_scc_wake_mu);
}
#endif
