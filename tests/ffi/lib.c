/* Tiny hand-written C library exercised by tests/ffi/main.sl: a
 * stand-in for "some real C library" that a slang program links
 * against via 'link "slffi";' and calls via 'extern fn'. */

#define _POSIX_C_SOURCE 200809L /* nanosleep, under -std=c11 */

#include <pthread.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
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

/* Structs (tests/ffi_struct). The slang side declares each the same way;
 * the sizes and offsets reported here are what its layout must match. */
typedef struct {
    int8_t tag;
    double x;
    int32_t n;
    bool on;
    int16_t s;
} sl_ffi_mixed;

typedef struct {
    float x, y;
} sl_ffi_pt;

typedef struct {
    sl_ffi_pt lo, hi;
} sl_ffi_rect;

typedef struct {
    float v[3];
} sl_ffi_vec3;

typedef struct sl_ffi_rec {
    uint8_t name[16];
    int32_t grid[2][3];
    sl_ffi_pt pts[2];
    struct sl_ffi_rec *next;
    void *label;
} sl_ffi_rec;

int64_t sl_ffi_mixed_size(void) { return (int64_t)sizeof(sl_ffi_mixed); }
int64_t sl_ffi_rec_size(void) { return (int64_t)sizeof(sl_ffi_rec); }

/* by value, both ways: two registers, or through memory */
sl_ffi_mixed sl_ffi_mixed_next(sl_ffi_mixed m) {
    m.tag = (int8_t)(m.tag + 1);
    m.x *= 2;
    m.n -= 1;
    m.on = !m.on;
    m.s = (int16_t)(m.s * 3);
    return m;
}

sl_ffi_pt sl_ffi_pt_swap(sl_ffi_pt p) { return (sl_ffi_pt){p.y, p.x}; }

float sl_ffi_rect_area(sl_ffi_rect r) {
    return (r.hi.x - r.lo.x) * (r.hi.y - r.lo.y);
}

sl_ffi_vec3 sl_ffi_vec3_twice(sl_ffi_vec3 v, float k) {
    for (int i = 0; i < 3; i++)
        v.v[i] *= k;
    return v;
}

/* fills one in, name with no NUL when it is full */
void sl_ffi_rec_fill(sl_ffi_rec *r, int32_t n) {
    memset(r, 0, sizeof *r);
    memset(r->name, 'n', (size_t)n);
    for (int i = 0; i < 6; i++)
        r->grid[i / 3][i % 3] = i * 10;
    r->pts[1] = (sl_ffi_pt){1.5f, 2.5f};
    r->label = "a label";
}

int32_t sl_ffi_rec_sum(const sl_ffi_rec *r) {
    int32_t t = 0;
    for (; r; r = r->next)
        for (int i = 0; i < 6; i++)
            t += r->grid[i / 3][i % 3];
    return t;
}

int32_t sl_ffi_sum_u8(const uint8_t *p, int32_t n) {
    int32_t t = 0;
    for (int32_t i = 0; i < n; i++)
        t += p[i];
    return t;
}

/* memory the caller frees */
char *sl_ffi_new_str(int32_t n) {
    char *s = malloc((size_t)n + 1);
    if (s) {
        memset(s, 'm', (size_t)n);
        s[n] = '\0';
    }
    return s;
}

uint8_t *sl_ffi_new_bytes(int32_t n) {
    uint8_t *p = malloc((size_t)n);
    for (int32_t i = 0; p && i < n; i++)
        p[i] = (uint8_t)i;
    return p;
}
