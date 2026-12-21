/* Standalone C unit test suite for runtime/sl_rc.c (Tier 3 allocator + RC).
 * Verified under plain -O2, AddressSanitizer+LeakSanitizer, and ThreadSanitizer. */

#define SL_MEM_VERIFY 1
#define SL_RC_STANDALONE 1
#include "sl_rc.c"

/* built without the cycle collector (sl_orc.c): its hooks do nothing */
SL_API void sl_orc_register_root(void *p) { (void)p; }
SL_API void sl_orc_forget_root(void *p) { (void)p; }

#include <assert.h>
#include <pthread.h>

typedef struct Node {
    int value;
    struct Node *next;
} Node;

enum {
    TID_RAW = 0,
    TID_NODE = 1,
};

static void node_drop(void *p) {
    Node *n = (Node *)p;
    sl_release(n->next);
}

static void node_share(void *p) {
    Node *n = (Node *)p;
    sl_mark_shared_deep(n->next);
}

static const sl_type_desc test_types[2] = {
    { NULL, NULL, NULL, 0, 0, "raw" },
    { node_drop, node_share, NULL, sizeof(Node), 0, "Node" },
};

static Node *make_node(int val, Node *next) {
    Node *n = (Node *)sl_rc_alloc(sizeof(Node), TID_NODE, 0);
    n->value = val;
    n->next = next; /* takes ownership of `next` */
    return n;
}

static void test_basic_rc_and_uniqueness(void) {
    sl_mem_stats_reset();
    Node *a = make_node(42, NULL);
    assert(a->value == 42);
    assert(sl_is_unique(a) == 1);

    sl_retain(a);
    assert(sl_is_unique(a) == 0);

    sl_release(a);
    assert(sl_is_unique(a) == 1);

    sl_release(a);
    assert(sl_mem_verify_check() == 0);
}

static void test_deep_list_no_stack_overflow(void) {
    sl_mem_stats_reset();
    const int N = 100000;
    Node *head = NULL;
    for (int i = 0; i < N; i++) {
        head = make_node(i, head);
    }
    /* Dropping 100,000 linked nodes iteratively must not blow the C stack. */
    sl_release(head);
    sl_mem_stats s = sl_mem_stats_get();
    assert(s.tier3_allocs == (uint64_t)N);
    assert(s.tier3_frees == (uint64_t)N);
    assert(sl_mem_verify_check() == 0);
}

static void *consumer_move_thread(void *arg) {
    Node *head = (Node *)arg;
    /* Verify contents, then drop on a different thread (non-atomic move!). */
    int sum = 0;
    for (Node *cur = head; cur; cur = cur->next)
        sum += cur->value;
    assert(sum == 1 + 2 + 3);
    sl_release(head);
    return NULL;
}

static void test_cross_thread_move(void) {
    sl_mem_stats_reset();
    Node *n3 = make_node(3, NULL);
    Node *n2 = make_node(2, n3);
    Node *n1 = make_node(1, n2);
    /* Ownership transferred to worker thread with zero atomic RC. */
    pthread_t th;
    assert(pthread_create(&th, NULL, consumer_move_thread, n1) == 0);
    assert(pthread_join(th, NULL) == 0);
    assert(sl_mem_verify_check() == 0);
}

typedef struct SharedArg {
    Node *root;
    int   iters;
} SharedArg;

static void *shared_worker(void *arg) {
    SharedArg *sa = (SharedArg *)arg;
    for (int i = 0; i < sa->iters; i++) {
        sl_retain(sa->root);
        assert(sa->root->value == 10);
        assert(sa->root->next->value == 20);
        sl_release(sa->root);
    }
    sl_release(sa->root);
    return NULL;
}

static void test_shared_concurrent_rc(void) {
    sl_mem_stats_reset();
    Node *child = make_node(20, NULL);
    Node *root = make_node(10, child);
    sl_mark_shared_deep(root);

    sl_mem_stats s0 = sl_mem_stats_get();
    assert(s0.share_promotions == 2);

    const int NTHREADS = 8;
    pthread_t threads[NTHREADS];
    SharedArg args[NTHREADS];
    for (int i = 0; i < NTHREADS; i++) {
        sl_retain(root);
        args[i].root = root;
        args[i].iters = 50000;
        assert(pthread_create(&threads[i], NULL, shared_worker, &args[i]) == 0);
    }
    sl_release(root);
    for (int i = 0; i < NTHREADS; i++) {
        assert(pthread_join(threads[i], NULL) == 0);
    }
    assert(sl_mem_verify_check() == 0);
}

static void test_arena_flag_ignored(void) {
    sl_mem_stats_reset();
    /* Simulate a Tier 2 arena-backed object on the stack. */
    struct {
        sl_rc_prefix pre;
        Node payload;
    } fake;
    memset(&fake, 0, sizeof(fake));
    fake.pre.hdr.rc = 1;
    fake.pre.hdr.type_id = TID_NODE;
    fake.pre.hdr.flags = SL_HDR_ARENA;
    fake.payload.value = 99;

    sl_retain(&fake.payload);
    sl_release(&fake.payload);
    sl_release(&fake.payload);
    assert(fake.pre.hdr.rc == 1); /* unchanged */
    assert(sl_mem_verify_check() == 0);
}

int main(void) {
    sl_rc_register_types(test_types, 2);
    test_basic_rc_and_uniqueness();
    test_deep_list_no_stack_overflow();
    test_cross_thread_move();
    test_shared_concurrent_rc();
    test_arena_flag_ignored();
    sl_rc_flush_tcache();
    printf("PASS test_rc (all 5 suites, 0 leaks)\n");
    return 0;
}
