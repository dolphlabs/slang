/* The 'c' package: copies in and out of memory that C owns. */

#ifndef SL_C_H
#include "sl_c.h"
#endif

/* The string at p, or NULL for none. max is the size of the array it is
 * in, or -1 when only its NUL says where it ends. */
SL_API const char *sl_c_str(const void *p, long long max) {
    if (!p)
        return NULL;
    if (max < 0)
        return sl_strdup((const char *)p);
    size_t n = strnlen((const char *)p, (size_t)max);
    return sl_str_from_n(p, n);
}

SL_API void sl_c_free(void *p) {
    sl_rt_preempt_disable();
    free(p);
    sl_rt_preempt_enable();
}

SL_API const char *sl_c_take_str(void *p, long long max) {
    const char *s = sl_c_str(p, max);
    sl_c_free(p);
    return s;
}

SL_API sl_bytes *sl_c_bytes(const void *p, long long n, const char *at) {
    if (n < 0)
        sl_rt_error_at("c.bytes: negative length", n, 0, at);
    if (!p && n)
        sl_rt_panic("c.bytes: the pointer is NULL", at);
    return sl_bytes_new((const unsigned char *)(p ? p : ""), n);
}

SL_API void *sl_c_alloc(size_t n, const char *at) {
    sl_rt_preempt_disable();
    void *p = calloc(1, n);
    sl_rt_preempt_enable();
    if (!p)
        sl_rt_panic("c.alloc: out of memory", at);
    return p;
}

/* ---- Handles: slang values C carries in a void * ----
 *
 * The handle is a slot's number and a count of how often it was reused,
 * not an address, so one that was dropped, or was never a handle, is told
 * apart from a live one. */

typedef struct {
    void *val;
    const char *type; /* a literal; NULL when free */
    int is_str;
    uint32_t gen;
    uint32_t next_free;
} sl_c_slot;

static pthread_mutex_t sl_c_held_mu = PTHREAD_MUTEX_INITIALIZER;
static sl_c_slot *sl_c_held;
static uint32_t sl_c_nheld, sl_c_cap;
static uint32_t sl_c_free_slot = UINT32_MAX;

/* Takes over a reference to val. */
SL_API void *sl_c_hold(void *val, const char *type, int is_str) {
    sl_rt_preempt_disable();
    pthread_mutex_lock(&sl_c_held_mu);
    uint32_t i = sl_c_free_slot;
    if (i != UINT32_MAX) {
        sl_c_free_slot = sl_c_held[i].next_free;
    } else {
        if (sl_c_nheld == sl_c_cap) {
            sl_c_cap = sl_c_cap ? sl_c_cap * 2 : 64;
            sl_c_held = (sl_c_slot *)realloc(sl_c_held,
                                             sl_c_cap * sizeof *sl_c_held);
            if (!sl_c_held) {
                fprintf(stderr, "slang: out of memory in c.hold\n");
                exit(1);
            }
        }
        i = sl_c_nheld++;
        sl_c_held[i].gen = 0;
    }
    sl_c_slot *s = &sl_c_held[i];
    s->val = val;
    s->type = type;
    s->is_str = is_str;
    s->gen++;
    uint64_t h = ((uint64_t)s->gen << 32) | ((uint64_t)i + 1);
    pthread_mutex_unlock(&sl_c_held_mu);
    sl_rt_preempt_enable();
    return (void *)(uintptr_t)h;
}

/* The slot of a live handle, or NULL. Under sl_c_held_mu. */
static sl_c_slot *sl_c_slot_of(void *handle) {
    uint64_t h = (uint64_t)(uintptr_t)handle;
    uint64_t i = (h & 0xffffffffu) - 1;
    if (!(h & 0xffffffffu) || i >= sl_c_nheld ||
        sl_c_held[i].gen != (uint32_t)(h >> 32) || !sl_c_held[i].type)
        return NULL;
    return &sl_c_held[i];
}

SL_API void *sl_c_get(void *handle, const char *type, const char *at) {
    sl_rt_preempt_disable();
    pthread_mutex_lock(&sl_c_held_mu);
    sl_c_slot *s = sl_c_slot_of(handle);
    const char *have = s ? s->type : NULL;
    void *val = NULL;
    if (have && (have == type || !strcmp(have, type))) {
        val = s->val;
        if (s->is_str)
            sl_retain_str((const char *)val);
        else
            sl_retain(val);
    }
    pthread_mutex_unlock(&sl_c_held_mu);
    sl_rt_preempt_enable();
    if (val)
        return val;
    char msg[512];
    if (!have)
        snprintf(msg, sizeof msg, "c.get: not a handle from c.hold, or it was "
                                  "already dropped");
    else
        snprintf(msg, sizeof msg, "c.get: the handle holds a %s, not a %s",
                 have, type);
    sl_rt_fail(msg, at, "");
}

SL_API void sl_c_drop(void *handle, const char *at) {
    sl_rt_preempt_disable();
    pthread_mutex_lock(&sl_c_held_mu);
    sl_c_slot *s = sl_c_slot_of(handle);
    void *val = NULL;
    int is_str = 0;
    if (s) {
        val = s->val;
        is_str = s->is_str;
        s->val = NULL;
        s->type = NULL;
        s->next_free = sl_c_free_slot;
        sl_c_free_slot = (uint32_t)(s - sl_c_held);
    }
    pthread_mutex_unlock(&sl_c_held_mu);
    sl_rt_preempt_enable();
    if (!s)
        sl_rt_fail("c.drop: not a handle from c.hold, or it was already "
                   "dropped", at, "");
    if (is_str)
        sl_release_str((const char *)val);
    else
        sl_release(val);
}
