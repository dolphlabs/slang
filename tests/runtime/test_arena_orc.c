/* Unit tests for runtime/sl_arena.c (Tier 2) and runtime/sl_orc.c (Cycle collector). */

#define SL_MEM_VERIFY 1
#define SL_RC_STANDALONE 1
#include "sl_rc.c"
#include "sl_arena.c"
#include "sl_orc.c"
SL_API void sl_scc_suspect(void *p) { (void)p; }

#include <assert.h>

typedef struct Leaf {
    int x;
} Leaf;

typedef struct CycleNode {
    int id;
    struct CycleNode *peer;
    Leaf *leaf;
} CycleNode;

enum {
    TID_RAW = 0,
    TID_LEAF = 1,
    TID_CYCLE = 2,
};

static void cycle_drop(void *p) {
    CycleNode *c = (CycleNode *)p;
    if (c->peer) {
        sl_hdr *ph = sl_hdr_of(c->peer);
        if (ph->rc > 0) sl_release(c->peer);
        c->peer = NULL;
    }
    if (c->leaf) {
        sl_release(c->leaf);
        c->leaf = NULL;
    }
}

static void cycle_visit(void *p, void (*cb)(void *, void *), void *ctx) {
    CycleNode *c = (CycleNode *)p;
    if (c->peer) cb(c->peer, ctx);
}

static const sl_type_desc orc_types[3] = {
    { NULL, NULL, NULL, 0, 0, "raw" },
    { NULL, NULL, NULL, sizeof(Leaf), 0, "Leaf" },
    { cycle_drop, NULL, cycle_visit, sizeof(CycleNode), SL_HDR_CYCLIC, "CycleNode" },
};

static void test_arena_1m_loop_rewind_flat_memory(void) {
    sl_t2_arena a;
    sl_t2_arena_init(&a);
    for (int i = 0; i < 1000000; i++) {
        sl_t2_arena_mark m = sl_t2_arena_save(&a);
        int *x = (int *)sl_t2_arena_alloc(&a, 64, TID_RAW);
        *x = i;
        /* Retain/release on arena-backed pointer must be a safe no-op. */
        sl_retain(x);
        sl_release(x);
        sl_t2_arena_rewind(&a, m);
    }
    /* Peak memory across 1,000,000 iterations must stay tiny (1 slab). */
    assert(a.bytes_live == 0);
    assert(a.bytes_peak <= 256);
    sl_t2_arena_destroy(&a);
}

static void test_arena_spill_and_nested_marks(void) {
    sl_t2_arena a;
    sl_t2_arena_init(&a);
    sl_t2_arena_mark m0 = sl_t2_arena_save(&a);
    void *small = sl_t2_arena_alloc(&a, 128, TID_RAW);
    assert(small != NULL);
    sl_t2_arena_mark m1 = sl_t2_arena_save(&a);
    /* Oversized 100 KB spill */
    void *big = sl_t2_arena_alloc(&a, 100 * 1024, TID_RAW);
    assert(big != NULL);
    sl_t2_arena_rewind(&a, m1);
    assert(a.spills == NULL);
    sl_t2_arena_rewind(&a, m0);
    assert(a.bytes_live == 0);
    sl_t2_arena_destroy(&a);
}

static void test_orc_reclaims_cycle_and_acyclic_child(void) {
    sl_mem_stats_reset();
    CycleNode *a = (CycleNode *)sl_rc_alloc(sizeof(CycleNode), TID_CYCLE, SL_HDR_CYCLIC);
    CycleNode *b = (CycleNode *)sl_rc_alloc(sizeof(CycleNode), TID_CYCLE, SL_HDR_CYCLIC);
    Leaf *lf = (Leaf *)sl_rc_alloc(sizeof(Leaf), TID_LEAF, 0);
    lf->x = 777;
    a->id = 1;
    b->id = 2;
    a->leaf = lf; /* owned by a */

    /* Create cycle: a <-> b */
    a->peer = b;
    sl_retain(b);
    b->peer = a;
    sl_retain(a);

    /* Drop external references; both have rc=1 due to cycle -> register as purple roots. */
    sl_release(a);
    sl_orc_register_root(a);
    sl_release(b);
    sl_orc_register_root(b);

    /* Collect cycles: a, b, AND acyclic child `lf` must all be freed! */
    sl_orc_collect();
    assert(sl_mem_verify_check() == 0);
}

static void test_orc_preserves_live_cycle(void) {
    sl_mem_stats_reset();
    CycleNode *a = (CycleNode *)sl_rc_alloc(sizeof(CycleNode), TID_CYCLE, SL_HDR_CYCLIC);
    CycleNode *b = (CycleNode *)sl_rc_alloc(sizeof(CycleNode), TID_CYCLE, SL_HDR_CYCLIC);
    a->peer = b; sl_retain(b);
    b->peer = a; sl_retain(a);

    /* Drop b's external ref, but KEEP a's external ref! */
    sl_release(b);
    sl_orc_register_root(b);
    sl_orc_collect();

    /* Both a and b must still be alive! */
    sl_mem_stats s = sl_mem_stats_get();
    assert(s.tier3_allocs - s.tier3_frees == 2);
    assert(a->peer == b && b->peer == a);

    /* Now drop a's external ref and collect. */
    sl_release(a);
    sl_orc_register_root(a);
    sl_orc_collect();
    assert(sl_mem_verify_check() == 0);
}

/* A task keeps a ring of linked objects and makes short-lived ones, each a
 * root for a moment before it dies, and now and then a garbage cycle. What
 * waits in the buffer must stay near what is alive: the trigger used to rise
 * as long as the task ran, and these rounds held 6,560 blocks. */
static void test_orc_buffer_stays_small(void) {
    enum { RING = 100, ROUNDS = 200000 };
    static CycleNode *ring[RING];
    sl_mem_stats_reset();
    for (int i = 0; i < RING; i++)
        ring[i] = (CycleNode *)sl_rc_alloc(sizeof(CycleNode), TID_CYCLE, SL_HDR_CYCLIC);
    for (int i = 0; i < RING; i++) {
        ring[i]->peer = ring[(i + 1) % RING];
        sl_retain(ring[i]->peer);
    }
    unsigned long long worst = 0;
    for (int i = 0; i < ROUNDS; i++) {
        CycleNode *n = (CycleNode *)sl_rc_alloc(sizeof(CycleNode), TID_CYCLE, SL_HDR_CYCLIC);
        n->peer = ring[i % RING];
        sl_retain(n->peer);
        sl_retain(n);
        sl_release(n);
        sl_release(n);
        if (i % 50 == 0) {
            CycleNode *c = (CycleNode *)sl_rc_alloc(sizeof(CycleNode), TID_CYCLE, SL_HDR_CYCLIC);
            c->peer = c;
            sl_retain(c);
            sl_release(c);
        }
        sl_mem_stats s = sl_mem_stats_get();
        if (s.tier3_allocs - s.tier3_frees > worst)
            worst = s.tier3_allocs - s.tier3_frees;
    }
    if (worst > 2000) {
        printf("FAIL %llu blocks held for %d live objects\n", worst, RING);
        exit(1);
    }
    for (int i = 0; i < RING; i++)
        sl_release(ring[i]);
    sl_orc_collect();
    assert(sl_mem_verify_check() == 0);
}

int main(void) {
    sl_rc_register_types(orc_types, 3);
    test_arena_1m_loop_rewind_flat_memory();
    test_arena_spill_and_nested_marks();
    test_orc_reclaims_cycle_and_acyclic_child();
    test_orc_preserves_live_cycle();
    test_orc_buffer_stays_small();
    sl_orc_shutdown_thread();
    sl_rc_flush_tcache();
    printf("PASS test_arena_orc (all 5 suites, 1M loop rewind + ORC cycles, 0 leaks)\n");
    return 0;
}
