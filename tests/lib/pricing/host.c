/* A C program using the library: values, errors, panics, threads, a second
 * library beside it, and the end. */
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>
#include "pricing.h"
#include "other.h"

/* ThreadSanitizer's own record of the call stack ends at 65536 */
#ifndef DEEP
#define DEEP 200000
#endif

static int bad;
#define CHECK(c) \
    ((c) ? (void)0 : (void)(bad = 1, fprintf(stderr, "line %d: %s\n", __LINE__, #c)))

static void add(int32_t i, void *ctx) { *(int *)ctx += i; }

/* a callback that calls back into the library */
static void nested(int32_t i, void *ctx) {
    char *err = NULL;
    int64_t out = 0;
    CHECK(price_quote(i == 1 ? "boom" : "ok", 1, &out, &err) == (i == 1));
    CHECK(i == 1 ? strstr(err, "no such sku: boom") != NULL : out == 1999);
    pricing_free(err);
    ++*(int *)ctx;
}

static void *thread(void *arg) {
    (void)arg;
    for (int i = 0; i < 2000; i++) {
        char *s = NULL;
        CHECK(price_json("a", 2, &s, NULL) == 0);
        CHECK(s && !strcmp(s, "{\"sku\":\"a\",\"total\":3998}"));
        pricing_free(s);
        if (i % 400 == 0)
            CHECK(price_parallel(3) == 5);
    }
    return NULL;
}

int main(int argc, char **argv) {
    struct sigaction before, after;
    signal(SIGPIPE, SIG_DFL); /* a CI runner may start us with it ignored */
    sigaction(SIGSEGV, NULL, &before);
    int64_t out = 0;
    char *err = NULL;
    CHECK(price_quote("a", 3, &out, &err) == 0 && out == 5997 && !err);
    sigaction(SIGSEGV, NULL, &after);
    CHECK(before.sa_handler == after.sa_handler);
    sigaction(SIGPIPE, NULL, &after);
    CHECK(after.sa_handler == SIG_DFL);

    CHECK(price_quote("a", 0, &out, &err) == 1);
    CHECK(err && !strcmp(err, "qty must be positive"));
    pricing_free(err);
    err = NULL;
    CHECK(price_quote("boom", 1, &out, &err) == 1);
    CHECK(err && strstr(err, "price_quote:18") && strstr(err, "no such sku: boom"));
    pricing_free(err);
    CHECK(price_quote("a", 0, NULL, NULL) == 1);

    uint8_t *b = NULL;
    size_t n = 0;
    CHECK(price_reverse((const uint8_t *)"a\0c", 3, &b, &n, NULL) == 0);
    CHECK(n == 3 && !memcmp(b, "c\0a", 3));
    pricing_free(b);
    CHECK(price_reverse(NULL, 0, &b, &n, NULL) == 1);

    char *l = price_label("  tea ");
    CHECK(!strcmp(l, "<tea>"));
    pricing_free(l);
    CHECK(price_tax(50) == 10.0);
    CHECK(price_ok(true, 4) && !price_ok(true, 3) && !price_ok(false, 9));
    price_reset();

    Line in = {5, 3, {1, 2, 3, 4}}, extra = {100, 0, {0}};
    Line r = price_line(in, &extra);
    CHECK(r.price == 115 && r.qty == 3 && r.tag[0] == 90 && r.tag[3] == 4);

    int sum = 0;
    CHECK(price_each(4, add, &sum) == 4 && sum == 6);
    sum = 0;
    price_each(3, nested, &sum);
    CHECK(sum == 3);

    CHECK(price_parallel(10) == 285);
    CHECK(price_deep(DEEP) == DEEP + 1);
    CHECK(price_spin(30));
    CHECK(other_twice(21) == 42);

    pthread_t t[8];
    for (int i = 0; i < 8; i++)
        pthread_create(&t[i], NULL, thread, NULL);
    for (int i = 0; i < 8; i++)
        pthread_join(t[i], NULL);

    /* a child of fork has no library threads: told so, not hung */
    pid_t pid = fork();
    if (pid == 0) {
        err = NULL;
        int st = price_quote("a", 1, &out, &err);
        _exit(st == 1 && err && strstr(err, "fork") ? 0 : 1);
    }
    int st = 1;
    waitpid(pid, &st, 0);
    CHECK(st == 0);

    if (argc > 1 && !strcmp(argv[1], "abort"))
        price_abort(5); /* no error to return: says why, and aborts */

    pricing_stop();
    pricing_stop();
    err = NULL;
    CHECK(price_quote("a", 1, &out, &err) == 1);
    CHECK(err && !strcmp(err, "the library was stopped"));
    pricing_free(err);
    CHECK(other_twice(4) == 8);
    other_stop();
    puts(bad ? "FAILED" : "ok");
    return bad;
}
