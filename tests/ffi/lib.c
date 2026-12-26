/* Tiny hand-written C library exercised by tests/ffi/main.sl: a
 * stand-in for "some real C library" that a slang program links
 * against via 'link "slffi";' and calls via 'extern fn'. */

#define _POSIX_C_SOURCE 200809L /* nanosleep, under -std=c11 */

#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>

int32_t sl_ffi_add(int32_t a, int32_t b) {
    return a + b;
}

const char *sl_ffi_greet(const char *name) {
    static char buf[128];
    snprintf(buf, sizeof(buf), "Hello, %s!", name);
    return buf;
}

typedef struct {
    int32_t n;
} sl_ffi_counter;

void *sl_ffi_counter_new(int32_t start) {
    sl_ffi_counter *c = (sl_ffi_counter *)malloc(sizeof(sl_ffi_counter));
    c->n = start;
    return c;
}

int32_t sl_ffi_counter_next(void *h) {
    sl_ffi_counter *c = (sl_ffi_counter *)h;
    c->n += 1;
    return c->n;
}

void sl_ffi_counter_free(void *h) {
    free(h);
}

int32_t sl_ffi_sum_bytes(void *ptr, int32_t len) {
    unsigned char *p = (unsigned char *)ptr;
    int32_t sum = 0;
    for (int32_t i = 0; i < len; i++)
        sum += p[i];
    return sum;
}

void *sl_ffi_null(void) {
    return NULL;
}

int32_t sl_ffi_store(int32_t *p, int32_t v) {
    *p = v;
    return v;
}

int32_t sl_ffi_deep_stack(int32_t depth, int32_t *out) {
    volatile unsigned char buf[4096];
    buf[0] = (unsigned char)(depth & 0xFF);
    buf[4095] = (unsigned char)((depth * 7 + 3) & 0xFF);
    int32_t sub = depth > 0 ? sl_ffi_deep_stack(depth - 1, out) : 0;
    int32_t res = sub + (int32_t)buf[0] + (int32_t)buf[4095];
    if (out)
        *out = res;
    return res;
}

int32_t sl_ffi_big_frame(int32_t seed) {
    volatile unsigned char buf[32768];
    buf[0] = (unsigned char)(seed & 0xFF);
    buf[16384] = (unsigned char)((seed + 11) & 0xFF);
    buf[32767] = (unsigned char)((seed + 29) & 0xFF);
    return seed + (int32_t)buf[0] + (int32_t)buf[16384] + (int32_t)buf[32767];
}

/* Strings C keeps owning (tests/ffi_str). */
const char *sl_ffi_shared_buf(int32_t n) {
    static char buf[32];
    snprintf(buf, sizeof(buf), "call %d", (int)n);
    return buf;
}

const char *sl_ffi_tls_buf(int32_t n) {
    static _Thread_local char buf[32];
    snprintf(buf, sizeof(buf), "task %d", (int)n);
    return buf;
}

const char *sl_ffi_after(const char *s, int32_t n) {
    return s + n;
}

const char *sl_ffi_maybe_str(int32_t yes) {
    return yes ? "found" : NULL;
}

/* Reads its argument and keeps nothing (tests/ffi_args). */
int32_t sl_ffi_str_len(const char *s) {
    int32_t n = 0;
    while (s[n])
        n++;
    return n;
}

/* A slow call (tests/ffi_blocking). Reports how many ran at once. */
static pthread_mutex_t slow_mu = PTHREAD_MUTEX_INITIALIZER;
static int32_t slow_now, slow_most;

int32_t sl_ffi_slow(int32_t ms, int32_t *out) {
    pthread_mutex_lock(&slow_mu);
    if (++slow_now > slow_most)
        slow_most = slow_now;
    pthread_mutex_unlock(&slow_mu);
    struct timespec ts = {ms / 1000, (ms % 1000) * 1000000L};
    nanosleep(&ts, NULL);
    if (out)
        *out = ms;
    pthread_mutex_lock(&slow_mu);
    slow_now--;
    pthread_mutex_unlock(&slow_mu);
    return ms + 1;
}

int32_t sl_ffi_slow_most(void) {
    pthread_mutex_lock(&slow_mu);
    int32_t n = slow_most;
    pthread_mutex_unlock(&slow_mu);
    return n;
}

/* Reads s again after the wait: it must still be there. */
int32_t sl_ffi_slow_len(const char *s, int32_t ms) {
    struct timespec ts = {ms / 1000, (ms % 1000) * 1000000L};
    nanosleep(&ts, NULL);
    int32_t n = 0;
    while (s[n] == 'k')
        n++;
    return n;
}
