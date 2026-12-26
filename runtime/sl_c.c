/* The 'c' package: copies in and out of memory that C owns. */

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
