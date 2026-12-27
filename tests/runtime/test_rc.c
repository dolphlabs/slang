/* Standalone C unit test suite for runtime/sl_rc.c (Tier 3 allocator + RC).
 * Verified under plain -O2, AddressSanitizer+LeakSanitizer, and ThreadSanitizer. */

#define SL_MEM_VERIFY 1
#define SL_RC_STANDALONE 1
#include "sl_rc.c"

/* built without the cycle collector (sl_orc.c): its hooks do nothing */
SL_API void sl_orc_register_root(void *p) { (void)p; }
SL_API void sl_scc_suspect(void *p) { (void)p; }
SL_API void sl_orc_forget_root(void *p) { (void)p; }

#include <assert.h>
#include <pthread.h>
#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>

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

/* The count of a shared object that can be in a cycle carries the shared
 * collector's mark: a release clears it, a retain does not, moving a
 * reference out of a slot (sl_rc_unmark) does, and the count comes out right
 * with the mark set at any moment. */
#define TRACED (SL_HDR_SHARED | SL_HDR_TRACED)

static void *traced_worker(void *arg) {
    Node *n = (Node *)arg;
    for (int i = 0; i < 200000; i++) {
        sl_retain(n);
        if (i % 16 == 0)
            __atomic_fetch_or(&sl_hdr_of(n)->rc, SL_RC_MARK, __ATOMIC_ACQ_REL);
        sl_release(n);
    }
    return NULL;
}

static void test_traced_count(void) {
    sl_mem_stats_reset();
    Node *n = (Node *)sl_rc_alloc(sizeof(Node), TID_NODE, TRACED);
    uint32_t *rc = &sl_hdr_of(n)->rc;
    sl_retain(n);
    *rc |= SL_RC_MARK;
    sl_retain(n);
    assert(*rc == (SL_RC_MARK | 3u));
    sl_release(n);
    assert(*rc == 2);
    *rc |= SL_RC_MARK;
    sl_rc_unmark(n);
    assert(*rc == 2);
    pthread_t th[4];
    for (int i = 0; i < 4; i++)
        pthread_create(&th[i], NULL, traced_worker, n);
    for (int i = 0; i < 4; i++)
        pthread_join(th[i], NULL);
    assert((*rc & SL_RC_COUNT) == 2);
    /* a marked object still dies with its last reference */
    sl_release(n);
    *rc |= SL_RC_MARK;
    sl_release(n);
    assert(sl_mem_verify_check() == 0);
}

/* A reader under the guard sees each two-word store whole. */
static long guarded_slot[2];
static int guard_stop;

static void *guard_writer(void *arg) {
    long k = (long)arg;
    while (!__atomic_load_n(&guard_stop, __ATOMIC_RELAXED)) {
        void *g = sl_guard_enter(guarded_slot);
        guarded_slot[0] = k;
        guarded_slot[1] = -k;
        sl_guard_leave(g);
    }
    return NULL;
}

static void test_guard(void) {
    pthread_t th[3];
    for (long i = 0; i < 3; i++)
        pthread_create(&th[i], NULL, guard_writer, (void *)(i + 1));
    for (int i = 0; i < 100000; i++) {
        void *g = sl_guard_enter(guarded_slot);
        long a = guarded_slot[0], b = guarded_slot[1];
        sl_guard_leave(g);
        assert(a == -b);
    }
    __atomic_store_n(&guard_stop, 1, __ATOMIC_RELAXED);
    for (int i = 0; i < 3; i++)
        pthread_join(th[i], NULL);
}

/* A literal has no header, a block has one, and a str that is neither is
 * reported by a --mem-verify build before its "header" is written to. */
static void test_str_is_rc(void) {
    static const char table[] = "in the image too";
    assert(!sl_str_is_rc(NULL));
    assert(!sl_str_is_rc("literal"));
    assert(!sl_str_is_rc(table));
    char *s = (char *)sl_rc_alloc(8, 0, 0);
    assert(sl_str_is_rc(s));
    sl_retain_str(s);
    sl_release_str(s);
    sl_release_str(s);
    assert(sl_mem_verify_check() == 0);

    fflush(NULL);
    pid_t pid = fork();
    if (pid == 0) {
        if (!freopen("/dev/null", "w", stderr)) _exit(1);
        char *foreign = (char *)malloc(64);
        memset(foreign, 'x', 64);
        sl_retain_str(foreign + 32);
        _exit(0);
    }
    int st = 0;
    assert(pid > 0 && waitpid(pid, &st, 0) == pid);
    assert(WIFSIGNALED(st) && WTERMSIG(st) == SIGABRT);
}

int main(void) {
    sl_rc_register_types(test_types, 2);
    test_basic_rc_and_uniqueness();
    test_deep_list_no_stack_overflow();
    test_cross_thread_move();
    test_shared_concurrent_rc();
    test_arena_flag_ignored();
    test_traced_count();
    test_guard();
    test_str_is_rc();
    sl_rc_flush_tcache();
    printf("PASS test_rc (all 8 suites, 0 leaks)\n");
    return 0;
}
