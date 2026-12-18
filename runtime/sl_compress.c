#include <zlib.h>

/* The 'compress' package: gzip, zlib and raw DEFLATE over zlib.
 *
 * ---- green-thread rules this file obeys ---------------------------
 *
 * Every zlib call is bracketed with sl_rt_preempt_disable/enable. zlib
 * allocates through its own allocator (which lands in malloc), and an
 * async preemption inside malloc resumes the task on a different worker
 * while libc's arena locks still record the old thread as owner -- the
 * same hazard that made SQLite abort roughly one run in a hundred
 * before sl_sql.c was bracketed, and that sl_regex.c hit as
 * _os_unfair_lock_unowned_abort across 43 unbracketed mallocs.
 *
 * deflateInit2 reserves on the order of 256 KiB of working state up
 * front, so the stack is grown before the call for the same reason
 * sl_crypto.c and sl_tls.c grow theirs: the allocation itself is on the
 * heap, but the call path into it is deeper than a green task's
 * starting stack.
 *
 * ---- the output limit ----------------------------------------------
 *
 * Decompression checks its ceiling INSIDE the loop, before each
 * inflate() call, rather than by inspecting the result afterwards.
 * Checking afterwards means the allocation already happened, which is
 * exactly what the limit exists to prevent -- a 400 KiB input that
 * expands to 4 GiB must never reach 4 GiB of resident memory on the way
 * to being rejected. The buffer grows geometrically but is never
 * allowed past max_out. */

/* zlib's streaming interface wants a fixed scratch buffer per call. 64
 * KiB is large enough that a typical HTTP response finishes in one or
 * two passes and small enough to sit on a grown task stack. */
#define SL_Z_CHUNK 65536

/* Growth needs headroom in the deep C path that zlib's allocator takes;
 * the same size sl_crypto.c settled on for OpenSSL's dyld excursion. */
#define SL_COMPRESS_STACK() sl_rt_need_stack(SL_TASK_DYLD_STACK_SIZE)

static sl_res_bytes_str *sl_z_ok(sl_bytes *b) {
    sl_res_bytes_str *r = (sl_res_bytes_str *)sl_gc_alloc(
        sizeof(sl_res_bytes_str), sl_gc_trace_sl_res_bytes_str);
    r->ok = true;
    r->v = b;
    return r;
}

static sl_res_bytes_str *sl_z_err(const char *msg) {
    sl_res_bytes_str *r = (sl_res_bytes_str *)sl_gc_alloc(
        sizeof(sl_res_bytes_str), sl_gc_trace_sl_res_bytes_str);
    r->ok = false;
    r->e = sl_strdup(msg);
    return r;
}

/* zlib reports a code and sometimes a message; prefer the message,
   because "data error" locates the problem and "-3" does not. */
/* Scratch output buffers are this file's alone: freed once copied into the
 * result, when outgrown, and on every error return. Left to a collector
 * that no longer exists, zstd/brotli/lz4 leaked their buffers on every
 * call (compress_modern: about 70 KB a round trip). */
#ifdef SL_MEM_TRITIER
#define SL_Z_DROP(p) sl_release((void *)(p))
#else
#define SL_Z_DROP(p) ((void)(p))
#endif

static const char *sl_z_why(z_streamp zs, int rc) {
    if (zs && zs->msg) return zs->msg;
    switch (rc) {
    case Z_MEM_ERROR: return "out of memory";
    case Z_DATA_ERROR: return "corrupt or truncated input";
    case Z_BUF_ERROR: return "truncated input";
    case Z_STREAM_ERROR: return "invalid parameters";
    case Z_VERSION_ERROR: return "zlib version mismatch";
    default: return "zlib failed";
    }
}

/* windowBits selects the container: 15 is zlib (RFC 1950), 15|16 adds a
 * gzip wrapper (RFC 1952), and -15 means raw DEFLATE with no header at
 * all (RFC 1951). See pkg_compress/sigs.c on why all three are exposed. */
/* flush is Z_FINISH (a complete stream, ending in a final block) or
   Z_SYNC_FLUSH (everything out, byte aligned, and the stream left open:
   it ends in the empty stored block 00 00 ff ff, no final block, so
   more blocks may follow -- what RFC 7692 messages are). */
static sl_res_bytes_str *sl_z_compress(sl_bytes *in, int level,
                                       int window_bits, int flush) {
    SL_COMPRESS_STACK();
    if (level < 0 || level > 9)
        return sl_z_err("compression level must be between 0 and 9");

    long long inlen = in ? in->len : 0;
    const unsigned char *inptr = in ? in->ptr : (const unsigned char *)"";

    z_stream zs;
    memset(&zs, 0, sizeof(zs));
    sl_rt_preempt_disable();
    int rc = deflateInit2(&zs, level, Z_DEFLATED, window_bits, 8,
                          Z_DEFAULT_STRATEGY);
    sl_rt_preempt_enable();
    if (rc != Z_OK)
        return sl_z_err(sl_z_why(&zs, rc));

    /* deflateBound is zlib's own worst case, so one allocation and one
       pass suffice -- no growth loop, and no chance of a short write. */
    sl_rt_preempt_disable();
    /* a sync flush ends with an empty stored block that deflateBound,
       which assumes Z_FINISH, does not count */
    unsigned long bound = deflateBound(&zs, (unsigned long)inlen) + 16;
    sl_rt_preempt_enable();

    unsigned char *out = (unsigned char *)sl_gc_alloc(
        (size_t)(bound > 0 ? bound : 1), NULL);

    zs.next_in = (Bytef *)inptr;
    zs.avail_in = (uInt)inlen;
    zs.next_out = out;
    zs.avail_out = (uInt)bound;

    sl_rt_preempt_disable();
    rc = deflate(&zs, flush);
    unsigned long produced = zs.total_out;
    int done = flush == Z_FINISH ? rc == Z_STREAM_END : (rc == Z_OK && zs.avail_in == 0);
    const char *why = !done ? sl_z_why(&zs, rc) : NULL;
    deflateEnd(&zs);
    sl_rt_preempt_enable();

    if (why) {
#ifdef SL_MEM_TRITIER
        sl_release(out);
#endif
        return sl_z_err(why);
    }

    sl_bytes *b = sl_bytes_alloc((long long)produced);
    if (produced) memcpy(b->ptr, out, (size_t)produced);
#ifdef SL_MEM_TRITIER
    sl_release(out);
#endif
    return sl_z_ok(b);
}

static sl_res_bytes_str *sl_z_decompress(sl_bytes *in, long long max_out,
                                         int window_bits, const char *who) {
    SL_COMPRESS_STACK();
    if (max_out < 0)
        return sl_z_err("max_out must not be negative");
    if (!in || in->len == 0)
        return sl_z_err("empty input");

    z_stream zs;
    memset(&zs, 0, sizeof(zs));
    sl_rt_preempt_disable();
    int rc = inflateInit2(&zs, window_bits);
    sl_rt_preempt_enable();
    if (rc != Z_OK)
        return sl_z_err(sl_z_why(&zs, rc));

    zs.next_in = (Bytef *)in->ptr;
    zs.avail_in = (uInt)in->len;

    /* The buffer is allowed to reach max_out + 1, not max_out, and the
       limit is enforced on what was actually PRODUCED.
       
       One byte of slack, so that an output of exactly max_out does not
       depend on WHEN zlib reports Z_STREAM_END. It fills the buffer;
       whether it then declares the stream finished on that same call or
       waits for one with room to spare is an internal detail of how the
       trailer is drained. If it ever waits, a buffer capped at exactly
       max_out would look full-at-the-ceiling and a response the caller
       sized exactly right would be rejected.

       Honesty about this guard: the zlib here (1.2.12) does report
       Z_STREAM_END on the filling call, so removing the slack does NOT
       fail the test -- the behaviour it protects against could not be
       reproduced on this platform. It stays because the alternative is
       depending on an internal detail across every zlib the compiler
       might link, and "too big" is better decided by measuring the
       output than by inferring it from a full buffer.

       What IS demonstrated: the post-loop check below is load-bearing
       (removing it breaks the one-byte-short case), and the ceiling
       check inside the loop is load-bearing to the point that removing
       it makes this loop spin rather than over-allocate. */
    long long hard = max_out + 1;

    /* Start at a multiple of the input and grow, rather than allocating
       max_out up front: a caller may pass a generous ceiling for a
       response that turns out to be 2 KiB, and reserving the ceiling
       would make the limit itself the memory problem. */
    size_t cap = (size_t)(in->len * 4);
    if (cap < SL_Z_CHUNK) cap = SL_Z_CHUNK;
    if ((long long)cap > hard) cap = (size_t)hard;
    if (cap == 0) cap = 1;
    unsigned char *out = (unsigned char *)sl_gc_alloc(cap, NULL);
    size_t have = 0;

    for (;;) {
        if (have == cap) {
            /* The ceiling is enforced HERE, before the allocation that
               would cross it -- see this file's header. */
            if ((long long)cap >= hard) {
                sl_rt_preempt_disable();
                inflateEnd(&zs);
                sl_rt_preempt_enable();
#ifdef SL_MEM_TRITIER
                sl_release(out);
#endif
                char m[160];
                snprintf(m, sizeof(m),
                         "%s: output exceeds the %lld byte limit "
                         "(decompression bomb?)", who, max_out);
                return sl_z_err(m);
            }
            size_t next = cap * 2;
            if ((long long)next > hard) next = (size_t)hard;
            unsigned char *bigger = (unsigned char *)sl_gc_alloc(next, NULL);
            memcpy(bigger, out, have);
#ifdef SL_MEM_TRITIER
            sl_release(out);
#endif
            out = bigger;
            cap = next;
        }

        zs.next_out = out + have;
        zs.avail_out = (uInt)(cap - have);

        uInt in_before = zs.avail_in;
        size_t have_before = have;

        sl_rt_preempt_disable();
        rc = inflate(&zs, Z_NO_FLUSH);
        sl_rt_preempt_enable();

        have = cap - zs.avail_out;

        /* zlib's contract says Z_OK implies progress and Z_BUF_ERROR is
           how it reports the absence of it, so this should be
           unreachable. It is here because the alternative to being
           wrong about that is an infinite loop, and a hang is the least
           useful diagnosis available -- the same reason the mutex
           checks for recursive locking rather than trusting callers.
           Found by deliberately disabling the ceiling below, which made
           this loop spin instead of failing. */
        if (rc == Z_OK && zs.avail_in == in_before && have == have_before) {
            sl_rt_preempt_disable();
            inflateEnd(&zs);
            sl_rt_preempt_enable();
#ifdef SL_MEM_TRITIER
            sl_release(out);
#endif
            return sl_z_err("zlib made no progress (corrupt input)");
        }

        if (rc == Z_STREAM_END)
            break;
        if (rc == Z_OK || rc == Z_BUF_ERROR) {
            /* Z_BUF_ERROR with input left and no output room means grow
               and continue; with no input left it means truncated. */
            if (rc == Z_BUF_ERROR && zs.avail_in == 0 && have < cap) {
                sl_rt_preempt_disable();
                inflateEnd(&zs);
                sl_rt_preempt_enable();
#ifdef SL_MEM_TRITIER
                sl_release(out);
#endif
                return sl_z_err("truncated input");
            }
            continue;
        }
        {
            const char *why = sl_z_why(&zs, rc);
            char m[192];
            snprintf(m, sizeof(m), "%s: %s", who, why);
            sl_rt_preempt_disable();
            inflateEnd(&zs);
            sl_rt_preempt_enable();
#ifdef SL_MEM_TRITIER
            sl_release(out);
#endif
            return sl_z_err(m);
        }
    }

    sl_rt_preempt_disable();
    inflateEnd(&zs);
    sl_rt_preempt_enable();

    /* The stream can finish exactly as it crosses into the slack byte,
       so the limit is checked once more on the real figure. */
    if ((long long)have > max_out) {
#ifdef SL_MEM_TRITIER
        sl_release(out);
#endif
        char m[160];
        snprintf(m, sizeof(m),
                 "%s: output exceeds the %lld byte limit "
                 "(decompression bomb?)", who, max_out);
        return sl_z_err(m);
    }

    sl_bytes *b = sl_bytes_alloc((long long)have);
    if (have) memcpy(b->ptr, out, have);
#ifdef SL_MEM_TRITIER
    sl_release(out);
#endif
    return sl_z_ok(b);
}

/* Level 6 rather than Z_DEFAULT_COMPRESSION, which is the same 6 spelled
   as -1. Naming it means gzip() and gzip_level(b, 6) are visibly the
   same call, instead of differing by a sentinel. */
/* zlib's crc32 reads its table and the input and nothing else: no lock,
   no allocation, so no preempt bracket. Fed in 1 GiB pieces because its
   length is a uInt. */
SL_API long long sl_compress_crc32_update(long long crc, sl_bytes *in) {
    uLong c = (uLong)(crc & 0xffffffffLL);
    const unsigned char *p = in->ptr;
    long long left = in->len;
    while (left > 0) {
        uInt n = left > (1LL << 30) ? (uInt)(1u << 30) : (uInt)left;
        c = crc32(c, p, n);
        p += n;
        left -= n;
    }
    return (long long)(c & 0xffffffffUL);
}

SL_API long long sl_compress_crc32(sl_bytes *in) {
    return sl_compress_crc32_update(0, in);
}

SL_API sl_res_bytes_str *sl_compress_gzip(sl_bytes *in) {
    return sl_z_compress(in, 6, 15 | 16, Z_FINISH);
}

SL_API sl_res_bytes_str *sl_compress_gzip_level(sl_bytes *in,
                                                long long level) {
    return sl_z_compress(in, (int)level, 15 | 16, Z_FINISH);
}

SL_API sl_res_bytes_str *sl_compress_deflate(sl_bytes *in) {
    return sl_z_compress(in, 6, 15, Z_FINISH);
}

SL_API sl_res_bytes_str *sl_compress_deflate_raw(sl_bytes *in) {
    return sl_z_compress(in, 6, -15, Z_FINISH);
}

SL_API sl_res_bytes_str *sl_compress_gunzip(sl_bytes *in, long long max_out) {
    return sl_z_decompress(in, max_out, 15 | 16, "gunzip");
}

SL_API sl_res_bytes_str *sl_compress_inflate(sl_bytes *in, long long max_out) {
    return sl_z_decompress(in, max_out, 15, "inflate");
}

SL_API sl_res_bytes_str *sl_compress_inflate_raw(sl_bytes *in,
                                                 long long max_out) {
    return sl_z_decompress(in, max_out, -15, "inflate_raw");
}

/* Raw deflate that ends in a sync flush instead of a final block: the
   stream stays open, so a decompressor that keeps its state across
   messages reads on into the next. RFC 7692 (WebSocket permessage-
   deflate) sends exactly this, minus the trailing 00 00 ff ff. */
SL_API sl_res_bytes_str *sl_compress_deflate_raw_flush(sl_bytes *in) {
    return sl_z_compress(in, 6, -15, Z_SYNC_FLUSH);
}

#if defined(SLANG_COMPRESS_ZSTD) || defined(SLANG_COMPRESS_BROTLI) || \
    defined(SLANG_COMPRESS_LZ4)
static sl_res_rawptr_str *sl_comp_ok_ptr(void *p) {
    sl_res_rawptr_str *r = (sl_res_rawptr_str *)sl_gc_alloc(
        sizeof(sl_res_rawptr_str), sl_gc_trace_sl_res_rawptr_str);
    r->ok = true;
    r->v = p;
    return r;
}

static sl_res_rawptr_str *sl_comp_err_ptr(const char *msg) {
    sl_res_rawptr_str *r = (sl_res_rawptr_str *)sl_gc_alloc(
        sizeof(sl_res_rawptr_str), sl_gc_trace_sl_res_rawptr_str);
    r->ok = false;
    r->e = sl_strdup(msg);
    return r;
}
#endif

/* ======================================================================
 * Zstandard (RFC 8878) — one-shot and streaming encode/decode
 * ====================================================================== */
#ifdef SLANG_COMPRESS_ZSTD
#include <zstd.h>

typedef struct {
    ZSTD_CCtx *cctx;
} sl_zstd_writer;

typedef struct {
    ZSTD_DCtx *dctx;
    long long max_out;
    long long produced;
} sl_zstd_reader;

SL_API sl_res_bytes_str *sl_compress_zstd_level(sl_bytes *in, long long level) {
    SL_COMPRESS_STACK();
    if (level < 1 || level > 22)
        return sl_z_err("zstd: compression level must be between 1 and 22");
    size_t inlen = (in && in->len > 0) ? (size_t)in->len : 0;
    const void *inptr = (in && in->ptr) ? (const void *)in->ptr : (const void *)"";
    size_t bound = ZSTD_compressBound(inlen);
    unsigned char *buf = (unsigned char *)sl_gc_alloc(bound > 0 ? bound : 1, NULL);
    sl_rt_preempt_disable();
    size_t rc = ZSTD_compress(buf, bound, inptr, inlen, (int)level);
    int is_err = ZSTD_isError(rc);
    const char *why = is_err ? ZSTD_getErrorName(rc) : NULL;
    sl_rt_preempt_enable();
    if (is_err) { SL_Z_DROP(buf); return sl_z_err(why ? why : "zstd compress failed"); }
    sl_bytes *b = sl_bytes_alloc((long long)rc);
    if (rc) memcpy(b->ptr, buf, rc);
    SL_Z_DROP(buf);
    return sl_z_ok(b);
}

SL_API sl_res_bytes_str *sl_compress_zstd(sl_bytes *in) {
    return sl_compress_zstd_level(in, 3);
}

SL_API sl_res_bytes_str *sl_compress_unzstd(sl_bytes *in, long long max_out) {
    SL_COMPRESS_STACK();
    if (max_out < 0)
        return sl_z_err("max_out must not be negative");
    if (!in || in->len == 0)
        return sl_z_err("unzstd: empty input");

    sl_rt_preempt_disable();
    ZSTD_DCtx *dctx = ZSTD_createDCtx();
    sl_rt_preempt_enable();
    if (!dctx) return sl_z_err("unzstd: out of memory");

    long long hard = max_out + 1;
    size_t cap = (size_t)(in->len * 4);
    if (cap < SL_Z_CHUNK) cap = SL_Z_CHUNK;
    if ((long long)cap > hard) cap = (size_t)hard;
    if (cap == 0) cap = 1;
    unsigned char *out = (unsigned char *)sl_gc_alloc(cap, NULL);
    size_t have = 0;

    ZSTD_inBuffer zin = { in->ptr, (size_t)in->len, 0 };
    size_t last_rc = 1;
    while (zin.pos < zin.size || last_rc != 0) {
        if (have == cap) {
            if ((long long)cap >= hard) {
                sl_rt_preempt_disable();
                ZSTD_freeDCtx(dctx);
                sl_rt_preempt_enable();
                char m[160];
                snprintf(m, sizeof(m),
                         "unzstd: output exceeds the %lld byte limit "
                         "(decompression bomb?)", max_out);
                { SL_Z_DROP(out); return sl_z_err(m); }
            }
            size_t next = cap * 2;
            if ((long long)next > hard) next = (size_t)hard;
            unsigned char *bigger = (unsigned char *)sl_gc_alloc(next, NULL);
            memcpy(bigger, out, have);
            SL_Z_DROP(out);
            out = bigger;
            cap = next;
        }
        ZSTD_outBuffer zout = { out + have, cap - have, 0 };
        size_t pos_before = zin.pos;
        sl_rt_preempt_disable();
        last_rc = ZSTD_decompressStream(dctx, &zout, &zin);
        int is_err = ZSTD_isError(last_rc);
        const char *why = is_err ? ZSTD_getErrorName(last_rc) : NULL;
        sl_rt_preempt_enable();
        if (is_err) {
            sl_rt_preempt_disable();
            ZSTD_freeDCtx(dctx);
            sl_rt_preempt_enable();
            char m[192];
            snprintf(m, sizeof(m), "unzstd: %s", why ? why : "corrupt input");
            { SL_Z_DROP(out); return sl_z_err(m); }
        }
        have += zout.pos;
        if (zin.pos == pos_before && zout.pos == 0) {
            if (zin.pos == zin.size && last_rc != 0) {
                sl_rt_preempt_disable();
                ZSTD_freeDCtx(dctx);
                sl_rt_preempt_enable();
                { SL_Z_DROP(out); return sl_z_err("unzstd: truncated input"); }
            }
            break;
        }
    }

    sl_rt_preempt_disable();
    ZSTD_freeDCtx(dctx);
    sl_rt_preempt_enable();

    if ((long long)have > max_out) {
        char m[160];
        snprintf(m, sizeof(m),
                 "unzstd: output exceeds the %lld byte limit "
                 "(decompression bomb?)", max_out);
        { SL_Z_DROP(out); return sl_z_err(m); }
    }
    sl_bytes *b = sl_bytes_alloc((long long)have);
    if (have) memcpy(b->ptr, out, have);
    SL_Z_DROP(out);
    return sl_z_ok(b);
}

SL_API sl_res_rawptr_str *sl_compress_zstd_writer(long long level) {
    SL_COMPRESS_STACK();
    if (level < 1 || level > 22)
        return sl_comp_err_ptr("zstd: compression level must be between 1 and 22");
    sl_rt_preempt_disable();
    sl_zstd_writer *w = (sl_zstd_writer *)malloc(sizeof(sl_zstd_writer));
    ZSTD_CCtx *cctx = w ? ZSTD_createCCtx() : NULL;
    size_t rc = cctx ? ZSTD_CCtx_setParameter(cctx, ZSTD_c_compressionLevel, (int)level) : 0;
    int bad = (!w || !cctx || ZSTD_isError(rc));
    const char *why = (cctx && ZSTD_isError(rc)) ? ZSTD_getErrorName(rc) : "out of memory";
    if (bad) {
        if (cctx) ZSTD_freeCCtx(cctx);
        free(w);
        w = NULL;
    } else {
        w->cctx = cctx;
    }
    sl_rt_preempt_enable();
    if (!w) return sl_comp_err_ptr(why);
    return sl_comp_ok_ptr(w);
}

static sl_res_bytes_str *sl_zstd_stream_step(sl_zstd_writer *w,
                                             const unsigned char *inptr,
                                             size_t inlen,
                                             ZSTD_EndDirective mode) {
    if (!w || !w->cctx) return sl_z_err("zstd: writer is closed");
    size_t cap = SL_Z_CHUNK;
    unsigned char *out = (unsigned char *)sl_gc_alloc(cap, NULL);
    size_t have = 0;
    ZSTD_inBuffer zin = { inptr, inlen, 0 };
    for (;;) {
        if (have == cap) {
            size_t next = cap * 2;
            unsigned char *bigger = (unsigned char *)sl_gc_alloc(next, NULL);
            memcpy(bigger, out, have);
            SL_Z_DROP(out);
            out = bigger;
            cap = next;
        }
        ZSTD_outBuffer zout = { out + have, cap - have, 0 };
        sl_rt_preempt_disable();
        size_t rem = ZSTD_compressStream2(w->cctx, &zout, &zin, mode);
        int is_err = ZSTD_isError(rem);
        const char *why = is_err ? ZSTD_getErrorName(rem) : NULL;
        sl_rt_preempt_enable();
        if (is_err) { SL_Z_DROP(out); return sl_z_err(why ? why : "zstd stream failed"); }
        have += zout.pos;
        int done = (mode == ZSTD_e_continue) ? (zin.pos == zin.size) : (rem == 0);
        if (done) break;
    }
    sl_bytes *b = sl_bytes_alloc((long long)have);
    if (have) memcpy(b->ptr, out, have);
    SL_Z_DROP(out);
    return sl_z_ok(b);
}

SL_API sl_res_bytes_str *sl_compress_zstd_write(void *wv, sl_bytes *data) {
    SL_COMPRESS_STACK();
    size_t n = (data && data->len > 0) ? (size_t)data->len : 0;
    const unsigned char *p = (data && data->ptr) ? data->ptr : (const unsigned char *)"";
    return sl_zstd_stream_step((sl_zstd_writer *)wv, p, n, ZSTD_e_continue);
}

SL_API sl_res_bytes_str *sl_compress_zstd_flush(void *wv) {
    SL_COMPRESS_STACK();
    return sl_zstd_stream_step((sl_zstd_writer *)wv, (const unsigned char *)"", 0, ZSTD_e_flush);
}

SL_API sl_res_bytes_str *sl_compress_zstd_finish(void *wv) {
    SL_COMPRESS_STACK();
    sl_zstd_writer *w = (sl_zstd_writer *)wv;
    sl_res_bytes_str *res = sl_zstd_stream_step(w, (const unsigned char *)"", 0, ZSTD_e_end);
    if (w) {
        sl_rt_preempt_disable();
        if (w->cctx) ZSTD_freeCCtx(w->cctx);
        w->cctx = NULL;
        free(w);
        sl_rt_preempt_enable();
    }
    return res;
}

SL_API sl_res_rawptr_str *sl_compress_zstd_reader(long long max_out) {
    SL_COMPRESS_STACK();
    if (max_out < 0) return sl_comp_err_ptr("max_out must not be negative");
    sl_rt_preempt_disable();
    sl_zstd_reader *r = (sl_zstd_reader *)malloc(sizeof(sl_zstd_reader));
    ZSTD_DCtx *dctx = r ? ZSTD_createDCtx() : NULL;
    if (!r || !dctx) {
        if (dctx) ZSTD_freeDCtx(dctx);
        free(r);
        r = NULL;
    } else {
        r->dctx = dctx;
        r->max_out = max_out;
        r->produced = 0;
    }
    sl_rt_preempt_enable();
    if (!r) return sl_comp_err_ptr("zstd: out of memory");
    return sl_comp_ok_ptr(r);
}

SL_API sl_res_bytes_str *sl_compress_zstd_read(void *rv, sl_bytes *chunk) {
    SL_COMPRESS_STACK();
    sl_zstd_reader *r = (sl_zstd_reader *)rv;
    if (!r || !r->dctx) return sl_z_err("zstd: reader is closed");
    if (!chunk || chunk->len == 0) return sl_z_ok(sl_bytes_alloc(0));

    long long rem_budget = r->max_out - r->produced;
    long long hard = rem_budget + 1;
    size_t cap = (size_t)(chunk->len * 4);
    if (cap < 4096) cap = 4096;
    if (cap > SL_Z_CHUNK) cap = SL_Z_CHUNK;
    if ((long long)cap > hard) cap = (size_t)hard;
    if (cap == 0) cap = 1;
    unsigned char *out = (unsigned char *)sl_gc_alloc(cap, NULL);
    size_t have = 0;

    ZSTD_inBuffer zin = { chunk->ptr, (size_t)chunk->len, 0 };
    while (zin.pos < zin.size) {
        if (have == cap) {
            if ((long long)cap >= hard) {
                char m[160];
                snprintf(m, sizeof(m),
                         "unzstd: output exceeds the %lld byte limit "
                         "(decompression bomb?)", r->max_out);
                { SL_Z_DROP(out); return sl_z_err(m); }
            }
            size_t next = cap * 2;
            if ((long long)next > hard) next = (size_t)hard;
            unsigned char *bigger = (unsigned char *)sl_gc_alloc(next, NULL);
            memcpy(bigger, out, have);
            SL_Z_DROP(out);
            out = bigger;
            cap = next;
        }
        ZSTD_outBuffer zout = { out + have, cap - have, 0 };
        size_t pos_before = zin.pos;
        sl_rt_preempt_disable();
        size_t rc = ZSTD_decompressStream(r->dctx, &zout, &zin);
        int is_err = ZSTD_isError(rc);
        const char *why = is_err ? ZSTD_getErrorName(rc) : NULL;
        sl_rt_preempt_enable();
        if (is_err) { SL_Z_DROP(out); return sl_z_err(why ? why : "unzstd: corrupt input"); }
        have += zout.pos;
        if (zin.pos == pos_before && zout.pos == 0) break;
    }
    if (r->produced + (long long)have > r->max_out) {
        char m[160];
        snprintf(m, sizeof(m),
                 "unzstd: output exceeds the %lld byte limit "
                 "(decompression bomb?)", r->max_out);
        { SL_Z_DROP(out); return sl_z_err(m); }
    }
    r->produced += (long long)have;
    sl_bytes *b = sl_bytes_alloc((long long)have);
    if (have) memcpy(b->ptr, out, have);
    SL_Z_DROP(out);
    return sl_z_ok(b);
}

SL_API void sl_compress_zstd_reader_close(void *rv) {
    sl_zstd_reader *r = (sl_zstd_reader *)rv;
    if (!r) return;
    sl_rt_preempt_disable();
    if (r->dctx) ZSTD_freeDCtx(r->dctx);
    r->dctx = NULL;
    free(r);
    sl_rt_preempt_enable();
}
#endif /* SLANG_COMPRESS_ZSTD */

/* ======================================================================
 * Brotli (RFC 7932) — one-shot and streaming encode/decode
 * ====================================================================== */
#ifdef SLANG_COMPRESS_BROTLI
#include <brotli/decode.h>
#include <brotli/encode.h>

typedef struct {
    BrotliEncoderState *enc;
} sl_br_writer;

typedef struct {
    BrotliDecoderState *dec;
    long long max_out;
    long long produced;
} sl_br_reader;

SL_API sl_res_bytes_str *sl_compress_brotli_level(sl_bytes *in, long long level) {
    SL_COMPRESS_STACK();
    if (level < 0 || level > 11)
        return sl_z_err("brotli: compression level must be between 0 and 11");
    size_t inlen = (in && in->len > 0) ? (size_t)in->len : 0;
    const uint8_t *inptr = (in && in->ptr) ? (const uint8_t *)in->ptr : (const uint8_t *)"";
    size_t bound = BrotliEncoderMaxCompressedSize(inlen);
    if (bound < 64) bound = 64;
    unsigned char *buf = (unsigned char *)sl_gc_alloc(bound, NULL);
    size_t out_len = bound;
    sl_rt_preempt_disable();
    BROTLI_BOOL ok = BrotliEncoderCompress((int)level, BROTLI_DEFAULT_WINDOW,
                                           BROTLI_MODE_GENERIC, inlen, inptr,
                                           &out_len, buf);
    sl_rt_preempt_enable();
    if (!ok) { SL_Z_DROP(buf); return sl_z_err("brotli: compress failed"); }
    sl_bytes *b = sl_bytes_alloc((long long)out_len);
    if (out_len) memcpy(b->ptr, buf, out_len);
    SL_Z_DROP(buf);
    return sl_z_ok(b);
}

SL_API sl_res_bytes_str *sl_compress_brotli(sl_bytes *in) {
    return sl_compress_brotli_level(in, 6);
}

SL_API sl_res_bytes_str *sl_compress_unbrotli(sl_bytes *in, long long max_out) {
    SL_COMPRESS_STACK();
    if (max_out < 0)
        return sl_z_err("max_out must not be negative");
    if (!in || in->len == 0)
        return sl_z_err("unbrotli: empty input");

    sl_rt_preempt_disable();
    BrotliDecoderState *dec = BrotliDecoderCreateInstance(NULL, NULL, NULL);
    sl_rt_preempt_enable();
    if (!dec) return sl_z_err("unbrotli: out of memory");

    long long hard = max_out + 1;
    size_t cap = (size_t)(in->len * 4);
    if (cap < SL_Z_CHUNK) cap = SL_Z_CHUNK;
    if ((long long)cap > hard) cap = (size_t)hard;
    if (cap == 0) cap = 1;
    unsigned char *out = (unsigned char *)sl_gc_alloc(cap, NULL);
    size_t have = 0;

    size_t avail_in = (size_t)in->len;
    const uint8_t *next_in = (const uint8_t *)in->ptr;
    for (;;) {
        if (have == cap) {
            if ((long long)cap >= hard) {
                sl_rt_preempt_disable();
                BrotliDecoderDestroyInstance(dec);
                sl_rt_preempt_enable();
                char m[160];
                snprintf(m, sizeof(m),
                         "unbrotli: output exceeds the %lld byte limit "
                         "(decompression bomb?)", max_out);
                { SL_Z_DROP(out); return sl_z_err(m); }
            }
            size_t next = cap * 2;
            if ((long long)next > hard) next = (size_t)hard;
            unsigned char *bigger = (unsigned char *)sl_gc_alloc(next, NULL);
            memcpy(bigger, out, have);
            SL_Z_DROP(out);
            out = bigger;
            cap = next;
        }
        size_t avail_out = cap - have;
        uint8_t *next_out = out + have;
        sl_rt_preempt_disable();
        BrotliDecoderResult rc = BrotliDecoderDecompressStream(
            dec, &avail_in, &next_in, &avail_out, &next_out, NULL);
        const char *why = (rc == BROTLI_DECODER_RESULT_ERROR)
            ? BrotliDecoderErrorString(BrotliDecoderGetErrorCode(dec))
            : NULL;
        sl_rt_preempt_enable();
        have = cap - avail_out;
        if (rc == BROTLI_DECODER_RESULT_SUCCESS) break;
        if (rc == BROTLI_DECODER_RESULT_NEEDS_MORE_OUTPUT) continue;
        sl_rt_preempt_disable();
        BrotliDecoderDestroyInstance(dec);
        sl_rt_preempt_enable();
        if (rc == BROTLI_DECODER_RESULT_NEEDS_MORE_INPUT)
            { SL_Z_DROP(out); return sl_z_err("unbrotli: truncated input"); }
        char m[192];
        snprintf(m, sizeof(m), "unbrotli: %s", why ? why : "corrupt input");
        { SL_Z_DROP(out); return sl_z_err(m); }
    }

    sl_rt_preempt_disable();
    BrotliDecoderDestroyInstance(dec);
    sl_rt_preempt_enable();

    if ((long long)have > max_out) {
        char m[160];
        snprintf(m, sizeof(m),
                 "unbrotli: output exceeds the %lld byte limit "
                 "(decompression bomb?)", max_out);
        { SL_Z_DROP(out); return sl_z_err(m); }
    }
    sl_bytes *b = sl_bytes_alloc((long long)have);
    if (have) memcpy(b->ptr, out, have);
    SL_Z_DROP(out);
    return sl_z_ok(b);
}

SL_API sl_res_rawptr_str *sl_compress_brotli_writer(long long level) {
    SL_COMPRESS_STACK();
    if (level < 0 || level > 11)
        return sl_comp_err_ptr("brotli: compression level must be between 0 and 11");
    sl_rt_preempt_disable();
    sl_br_writer *w = (sl_br_writer *)malloc(sizeof(sl_br_writer));
    BrotliEncoderState *enc = w ? BrotliEncoderCreateInstance(NULL, NULL, NULL) : NULL;
    if (!w || !enc) {
        if (enc) BrotliEncoderDestroyInstance(enc);
        free(w);
        w = NULL;
    } else {
        BrotliEncoderSetParameter(enc, BROTLI_PARAM_QUALITY, (uint32_t)level);
        w->enc = enc;
    }
    sl_rt_preempt_enable();
    if (!w) return sl_comp_err_ptr("brotli: out of memory");
    return sl_comp_ok_ptr(w);
}

static sl_res_bytes_str *sl_br_stream_step(sl_br_writer *w,
                                           const uint8_t *inptr,
                                           size_t inlen,
                                           BrotliEncoderOperation op) {
    if (!w || !w->enc) return sl_z_err("brotli: writer is closed");
    size_t cap = SL_Z_CHUNK;
    unsigned char *out = (unsigned char *)sl_gc_alloc(cap, NULL);
    size_t have = 0;
    size_t avail_in = inlen;
    const uint8_t *next_in = inptr;
    for (;;) {
        if (have == cap) {
            size_t next = cap * 2;
            unsigned char *bigger = (unsigned char *)sl_gc_alloc(next, NULL);
            memcpy(bigger, out, have);
            SL_Z_DROP(out);
            out = bigger;
            cap = next;
        }
        size_t avail_out = cap - have;
        uint8_t *next_out = out + have;
        sl_rt_preempt_disable();
        BROTLI_BOOL ok = BrotliEncoderCompressStream(
            w->enc, op, &avail_in, &next_in, &avail_out, &next_out, NULL);
        BROTLI_BOOL has_more = ok ? BrotliEncoderHasMoreOutput(w->enc) : BROTLI_FALSE;
        BROTLI_BOOL is_fin = (op == BROTLI_OPERATION_FINISH && ok)
            ? BrotliEncoderIsFinished(w->enc) : BROTLI_TRUE;
        sl_rt_preempt_enable();
        if (!ok) { SL_Z_DROP(out); return sl_z_err("brotli: stream compress failed"); }
        have = cap - avail_out;
        if (avail_in == 0 && !has_more && is_fin) break;
    }
    sl_bytes *b = sl_bytes_alloc((long long)have);
    if (have) memcpy(b->ptr, out, have);
    SL_Z_DROP(out);
    return sl_z_ok(b);
}

SL_API sl_res_bytes_str *sl_compress_brotli_write(void *wv, sl_bytes *data) {
    SL_COMPRESS_STACK();
    size_t n = (data && data->len > 0) ? (size_t)data->len : 0;
    const uint8_t *p = (data && data->ptr) ? (const uint8_t *)data->ptr : (const uint8_t *)"";
    return sl_br_stream_step((sl_br_writer *)wv, p, n, BROTLI_OPERATION_PROCESS);
}

SL_API sl_res_bytes_str *sl_compress_brotli_flush(void *wv) {
    SL_COMPRESS_STACK();
    return sl_br_stream_step((sl_br_writer *)wv, (const uint8_t *)"", 0, BROTLI_OPERATION_FLUSH);
}

SL_API sl_res_bytes_str *sl_compress_brotli_finish(void *wv) {
    SL_COMPRESS_STACK();
    sl_br_writer *w = (sl_br_writer *)wv;
    sl_res_bytes_str *res = sl_br_stream_step(w, (const uint8_t *)"", 0, BROTLI_OPERATION_FINISH);
    if (w) {
        sl_rt_preempt_disable();
        if (w->enc) BrotliEncoderDestroyInstance(w->enc);
        w->enc = NULL;
        free(w);
        sl_rt_preempt_enable();
    }
    return res;
}

SL_API sl_res_rawptr_str *sl_compress_brotli_reader(long long max_out) {
    SL_COMPRESS_STACK();
    if (max_out < 0) return sl_comp_err_ptr("max_out must not be negative");
    sl_rt_preempt_disable();
    sl_br_reader *r = (sl_br_reader *)malloc(sizeof(sl_br_reader));
    BrotliDecoderState *dec = r ? BrotliDecoderCreateInstance(NULL, NULL, NULL) : NULL;
    if (!r || !dec) {
        if (dec) BrotliDecoderDestroyInstance(dec);
        free(r);
        r = NULL;
    } else {
        r->dec = dec;
        r->max_out = max_out;
        r->produced = 0;
    }
    sl_rt_preempt_enable();
    if (!r) return sl_comp_err_ptr("brotli: out of memory");
    return sl_comp_ok_ptr(r);
}

SL_API sl_res_bytes_str *sl_compress_brotli_read(void *rv, sl_bytes *chunk) {
    SL_COMPRESS_STACK();
    sl_br_reader *r = (sl_br_reader *)rv;
    if (!r || !r->dec) return sl_z_err("brotli: reader is closed");
    if (!chunk || chunk->len == 0) return sl_z_ok(sl_bytes_alloc(0));

    long long rem_budget = r->max_out - r->produced;
    long long hard = rem_budget + 1;
    size_t cap = (size_t)(chunk->len * 4);
    if (cap < 4096) cap = 4096;
    if (cap > SL_Z_CHUNK) cap = SL_Z_CHUNK;
    if ((long long)cap > hard) cap = (size_t)hard;
    if (cap == 0) cap = 1;
    unsigned char *out = (unsigned char *)sl_gc_alloc(cap, NULL);
    size_t have = 0;

    size_t avail_in = (size_t)chunk->len;
    const uint8_t *next_in = (const uint8_t *)chunk->ptr;
    for (;;) {
        if (have == cap) {
            if ((long long)cap >= hard) {
                char m[160];
                snprintf(m, sizeof(m),
                         "unbrotli: output exceeds the %lld byte limit "
                         "(decompression bomb?)", r->max_out);
                { SL_Z_DROP(out); return sl_z_err(m); }
            }
            size_t next = cap * 2;
            if ((long long)next > hard) next = (size_t)hard;
            unsigned char *bigger = (unsigned char *)sl_gc_alloc(next, NULL);
            memcpy(bigger, out, have);
            SL_Z_DROP(out);
            out = bigger;
            cap = next;
        }
        size_t avail_out = cap - have;
        uint8_t *next_out = out + have;
        sl_rt_preempt_disable();
        BrotliDecoderResult rc = BrotliDecoderDecompressStream(
            r->dec, &avail_in, &next_in, &avail_out, &next_out, NULL);
        const char *why = (rc == BROTLI_DECODER_RESULT_ERROR)
            ? BrotliDecoderErrorString(BrotliDecoderGetErrorCode(r->dec))
            : NULL;
        sl_rt_preempt_enable();
        have = cap - avail_out;
        if (rc == BROTLI_DECODER_RESULT_ERROR)
            { SL_Z_DROP(out); return sl_z_err(why ? why : "unbrotli: corrupt input"); }
        if (rc == BROTLI_DECODER_RESULT_SUCCESS ||
            rc == BROTLI_DECODER_RESULT_NEEDS_MORE_INPUT)
            break;
    }
    if (r->produced + (long long)have > r->max_out) {
        char m[160];
        snprintf(m, sizeof(m),
                 "unbrotli: output exceeds the %lld byte limit "
                 "(decompression bomb?)", r->max_out);
        { SL_Z_DROP(out); return sl_z_err(m); }
    }
    r->produced += (long long)have;
    sl_bytes *b = sl_bytes_alloc((long long)have);
    if (have) memcpy(b->ptr, out, have);
    SL_Z_DROP(out);
    return sl_z_ok(b);
}

SL_API void sl_compress_brotli_reader_close(void *rv) {
    sl_br_reader *r = (sl_br_reader *)rv;
    if (!r) return;
    sl_rt_preempt_disable();
    if (r->dec) BrotliDecoderDestroyInstance(r->dec);
    r->dec = NULL;
    free(r);
    sl_rt_preempt_enable();
}
#endif /* SLANG_COMPRESS_BROTLI */

/* ======================================================================
 * LZ4 Frame format (LZ4F) — one-shot and streaming encode/decode
 * ====================================================================== */
#ifdef SLANG_COMPRESS_LZ4
#include <lz4frame.h>

typedef struct {
    LZ4F_cctx *cctx;
    LZ4F_preferences_t prefs;
    int started;
} sl_lz4_writer;

typedef struct {
    LZ4F_dctx *dctx;
    long long max_out;
    long long produced;
} sl_lz4_reader;

SL_API sl_res_bytes_str *sl_compress_lz4_level(sl_bytes *in, long long level) {
    SL_COMPRESS_STACK();
    if (level < 0 || level > 12)
        return sl_z_err("lz4: compression level must be between 0 and 12");
    size_t inlen = (in && in->len > 0) ? (size_t)in->len : 0;
    const void *inptr = (in && in->ptr) ? (const void *)in->ptr : (const void *)"";
    LZ4F_preferences_t prefs;
    memset(&prefs, 0, sizeof(prefs));
    prefs.compressionLevel = (int)level;
    prefs.frameInfo.contentChecksumFlag = LZ4F_contentChecksumEnabled;

    size_t bound = LZ4F_compressFrameBound(inlen, &prefs);
    unsigned char *buf = (unsigned char *)sl_gc_alloc(bound > 0 ? bound : 1, NULL);
    sl_rt_preempt_disable();
    size_t rc = LZ4F_compressFrame(buf, bound, inptr, inlen, &prefs);
    int is_err = LZ4F_isError(rc);
    const char *why = is_err ? LZ4F_getErrorName(rc) : NULL;
    sl_rt_preempt_enable();
    if (is_err) { SL_Z_DROP(buf); return sl_z_err(why ? why : "lz4 compress failed"); }
    sl_bytes *b = sl_bytes_alloc((long long)rc);
    if (rc) memcpy(b->ptr, buf, rc);
    SL_Z_DROP(buf);
    return sl_z_ok(b);
}

SL_API sl_res_bytes_str *sl_compress_lz4(sl_bytes *in) {
    return sl_compress_lz4_level(in, 0);
}

SL_API sl_res_bytes_str *sl_compress_unlz4(sl_bytes *in, long long max_out) {
    SL_COMPRESS_STACK();
    if (max_out < 0)
        return sl_z_err("max_out must not be negative");
    if (!in || in->len == 0)
        return sl_z_err("unlz4: empty input");

    sl_rt_preempt_disable();
    LZ4F_dctx *dctx = NULL;
    size_t crc = LZ4F_createDecompressionContext(&dctx, LZ4F_VERSION);
    int cerr = LZ4F_isError(crc);
    const char *cwhy = cerr ? LZ4F_getErrorName(crc) : NULL;
    sl_rt_preempt_enable();
    if (cerr || !dctx) return sl_z_err(cwhy ? cwhy : "unlz4: out of memory");

    long long hard = max_out + 1;
    size_t cap = (size_t)(in->len * 4);
    if (cap < SL_Z_CHUNK) cap = SL_Z_CHUNK;
    if ((long long)cap > hard) cap = (size_t)hard;
    if (cap == 0) cap = 1;
    unsigned char *out = (unsigned char *)sl_gc_alloc(cap, NULL);
    size_t have = 0;

    size_t src_pos = 0;
    size_t src_total = (size_t)in->len;
    size_t hint = 1;
    while (src_pos < src_total && hint != 0) {
        if (have == cap) {
            if ((long long)cap >= hard) {
                sl_rt_preempt_disable();
                LZ4F_freeDecompressionContext(dctx);
                sl_rt_preempt_enable();
                char m[160];
                snprintf(m, sizeof(m),
                         "unlz4: output exceeds the %lld byte limit "
                         "(decompression bomb?)", max_out);
                { SL_Z_DROP(out); return sl_z_err(m); }
            }
            size_t next = cap * 2;
            if ((long long)next > hard) next = (size_t)hard;
            unsigned char *bigger = (unsigned char *)sl_gc_alloc(next, NULL);
            memcpy(bigger, out, have);
            SL_Z_DROP(out);
            out = bigger;
            cap = next;
        }
        size_t dst_sz = cap - have;
        size_t src_sz = src_total - src_pos;
        sl_rt_preempt_disable();
        hint = LZ4F_decompress(dctx, out + have, &dst_sz,
                               in->ptr + src_pos, &src_sz, NULL);
        int is_err = LZ4F_isError(hint);
        const char *why = is_err ? LZ4F_getErrorName(hint) : NULL;
        sl_rt_preempt_enable();
        if (is_err) {
            sl_rt_preempt_disable();
            LZ4F_freeDecompressionContext(dctx);
            sl_rt_preempt_enable();
            char m[192];
            snprintf(m, sizeof(m), "unlz4: %s", why ? why : "corrupt input");
            { SL_Z_DROP(out); return sl_z_err(m); }
        }
        src_pos += src_sz;
        have += dst_sz;
        if (src_sz == 0 && dst_sz == 0) break;
    }

    sl_rt_preempt_disable();
    LZ4F_freeDecompressionContext(dctx);
    sl_rt_preempt_enable();

    if (hint != 0)
        { SL_Z_DROP(out); return sl_z_err("unlz4: truncated input"); }
    if ((long long)have > max_out) {
        char m[160];
        snprintf(m, sizeof(m),
                 "unlz4: output exceeds the %lld byte limit "
                 "(decompression bomb?)", max_out);
        { SL_Z_DROP(out); return sl_z_err(m); }
    }
    sl_bytes *b = sl_bytes_alloc((long long)have);
    if (have) memcpy(b->ptr, out, have);
    SL_Z_DROP(out);
    return sl_z_ok(b);
}

SL_API sl_res_rawptr_str *sl_compress_lz4_writer(long long level) {
    SL_COMPRESS_STACK();
    if (level < 0 || level > 12)
        return sl_comp_err_ptr("lz4: compression level must be between 0 and 12");
    sl_rt_preempt_disable();
    sl_lz4_writer *w = (sl_lz4_writer *)calloc(1, sizeof(sl_lz4_writer));
    LZ4F_cctx *cctx = NULL;
    size_t rc = w ? LZ4F_createCompressionContext(&cctx, LZ4F_VERSION) : 0;
    int bad = (!w || LZ4F_isError(rc) || !cctx);
    const char *why = (w && LZ4F_isError(rc)) ? LZ4F_getErrorName(rc) : "out of memory";
    if (bad) {
        if (cctx) LZ4F_freeCompressionContext(cctx);
        free(w);
        w = NULL;
    } else {
        w->cctx = cctx;
        w->prefs.compressionLevel = (int)level;
        w->prefs.frameInfo.contentChecksumFlag = LZ4F_contentChecksumEnabled;
        w->started = 0;
    }
    sl_rt_preempt_enable();
    if (!w) return sl_comp_err_ptr(why);
    return sl_comp_ok_ptr(w);
}

SL_API sl_res_bytes_str *sl_compress_lz4_write(void *wv, sl_bytes *data) {
    SL_COMPRESS_STACK();
    sl_lz4_writer *w = (sl_lz4_writer *)wv;
    if (!w || !w->cctx) return sl_z_err("lz4: writer is closed");
    size_t n = (data && data->len > 0) ? (size_t)data->len : 0;
    const void *p = (data && data->ptr) ? (const void *)data->ptr : (const void *)"";
    size_t hmax = w->started ? 0 : LZ4F_HEADER_SIZE_MAX;
    size_t bound = hmax + LZ4F_compressBound(n, &w->prefs) + 16;
    unsigned char *buf = (unsigned char *)sl_gc_alloc(bound > 0 ? bound : 1, NULL);
    size_t have = 0;
    sl_rt_preempt_disable();
    const char *why = NULL;
    if (!w->started) {
        size_t hrc = LZ4F_compressBegin(w->cctx, buf, bound, &w->prefs);
        if (LZ4F_isError(hrc)) why = LZ4F_getErrorName(hrc);
        else { have += hrc; w->started = 1; }
    }
    if (!why && n > 0) {
        size_t urc = LZ4F_compressUpdate(w->cctx, buf + have, bound - have, p, n, NULL);
        if (LZ4F_isError(urc)) why = LZ4F_getErrorName(urc);
        else have += urc;
    }
    sl_rt_preempt_enable();
    if (why) { SL_Z_DROP(buf); return sl_z_err(why); }
    sl_bytes *b = sl_bytes_alloc((long long)have);
    if (have) memcpy(b->ptr, buf, have);
    SL_Z_DROP(buf);
    return sl_z_ok(b);
}

SL_API sl_res_bytes_str *sl_compress_lz4_flush(void *wv) {
    SL_COMPRESS_STACK();
    sl_lz4_writer *w = (sl_lz4_writer *)wv;
    if (!w || !w->cctx) return sl_z_err("lz4: writer is closed");
    size_t bound = LZ4F_HEADER_SIZE_MAX + LZ4F_compressBound(0, &w->prefs) + 16;
    unsigned char *buf = (unsigned char *)sl_gc_alloc(bound, NULL);
    size_t have = 0;
    sl_rt_preempt_disable();
    const char *why = NULL;
    if (!w->started) {
        size_t hrc = LZ4F_compressBegin(w->cctx, buf, bound, &w->prefs);
        if (LZ4F_isError(hrc)) why = LZ4F_getErrorName(hrc);
        else { have += hrc; w->started = 1; }
    }
    if (!why) {
        size_t frc = LZ4F_flush(w->cctx, buf + have, bound - have, NULL);
        if (LZ4F_isError(frc)) why = LZ4F_getErrorName(frc);
        else have += frc;
    }
    sl_rt_preempt_enable();
    if (why) { SL_Z_DROP(buf); return sl_z_err(why); }
    sl_bytes *b = sl_bytes_alloc((long long)have);
    if (have) memcpy(b->ptr, buf, have);
    SL_Z_DROP(buf);
    return sl_z_ok(b);
}

SL_API sl_res_bytes_str *sl_compress_lz4_finish(void *wv) {
    SL_COMPRESS_STACK();
    sl_lz4_writer *w = (sl_lz4_writer *)wv;
    if (!w || !w->cctx) return sl_z_err("lz4: writer is closed");
    size_t bound = LZ4F_HEADER_SIZE_MAX + LZ4F_compressBound(0, &w->prefs) + 16;
    unsigned char *buf = (unsigned char *)sl_gc_alloc(bound, NULL);
    size_t have = 0;
    sl_rt_preempt_disable();
    const char *why = NULL;
    if (!w->started) {
        size_t hrc = LZ4F_compressBegin(w->cctx, buf, bound, &w->prefs);
        if (LZ4F_isError(hrc)) why = LZ4F_getErrorName(hrc);
        else { have += hrc; w->started = 1; }
    }
    if (!why) {
        size_t erc = LZ4F_compressEnd(w->cctx, buf + have, bound - have, NULL);
        if (LZ4F_isError(erc)) why = LZ4F_getErrorName(erc);
        else have += erc;
    }
    LZ4F_freeCompressionContext(w->cctx);
    w->cctx = NULL;
    free(w);
    sl_rt_preempt_enable();
    if (why) { SL_Z_DROP(buf); return sl_z_err(why); }
    sl_bytes *b = sl_bytes_alloc((long long)have);
    if (have) memcpy(b->ptr, buf, have);
    SL_Z_DROP(buf);
    return sl_z_ok(b);
}

SL_API sl_res_rawptr_str *sl_compress_lz4_reader(long long max_out) {
    SL_COMPRESS_STACK();
    if (max_out < 0) return sl_comp_err_ptr("max_out must not be negative");
    sl_rt_preempt_disable();
    sl_lz4_reader *r = (sl_lz4_reader *)malloc(sizeof(sl_lz4_reader));
    LZ4F_dctx *dctx = NULL;
    size_t rc = r ? LZ4F_createDecompressionContext(&dctx, LZ4F_VERSION) : 0;
    if (!r || LZ4F_isError(rc) || !dctx) {
        if (dctx) LZ4F_freeDecompressionContext(dctx);
        free(r);
        r = NULL;
    } else {
        r->dctx = dctx;
        r->max_out = max_out;
        r->produced = 0;
    }
    sl_rt_preempt_enable();
    if (!r) return sl_comp_err_ptr("lz4: out of memory");
    return sl_comp_ok_ptr(r);
}

SL_API sl_res_bytes_str *sl_compress_lz4_read(void *rv, sl_bytes *chunk) {
    SL_COMPRESS_STACK();
    sl_lz4_reader *r = (sl_lz4_reader *)rv;
    if (!r || !r->dctx) return sl_z_err("lz4: reader is closed");
    if (!chunk || chunk->len == 0) return sl_z_ok(sl_bytes_alloc(0));

    long long rem_budget = r->max_out - r->produced;
    long long hard = rem_budget + 1;
    size_t cap = (size_t)(chunk->len * 4);
    if (cap < 4096) cap = 4096;
    if (cap > SL_Z_CHUNK) cap = SL_Z_CHUNK;
    if ((long long)cap > hard) cap = (size_t)hard;
    if (cap == 0) cap = 1;
    unsigned char *out = (unsigned char *)sl_gc_alloc(cap, NULL);
    size_t have = 0;

    size_t src_pos = 0;
    size_t src_total = (size_t)chunk->len;
    while (src_pos < src_total) {
        if (have == cap) {
            if ((long long)cap >= hard) {
                char m[160];
                snprintf(m, sizeof(m),
                         "unlz4: output exceeds the %lld byte limit "
                         "(decompression bomb?)", r->max_out);
                { SL_Z_DROP(out); return sl_z_err(m); }
            }
            size_t next = cap * 2;
            if ((long long)next > hard) next = (size_t)hard;
            unsigned char *bigger = (unsigned char *)sl_gc_alloc(next, NULL);
            memcpy(bigger, out, have);
            SL_Z_DROP(out);
            out = bigger;
            cap = next;
        }
        size_t dst_sz = cap - have;
        size_t src_sz = src_total - src_pos;
        sl_rt_preempt_disable();
        size_t hint = LZ4F_decompress(r->dctx, out + have, &dst_sz,
                                      chunk->ptr + src_pos, &src_sz, NULL);
        int is_err = LZ4F_isError(hint);
        const char *why = is_err ? LZ4F_getErrorName(hint) : NULL;
        sl_rt_preempt_enable();
        if (is_err) { SL_Z_DROP(out); return sl_z_err(why ? why : "unlz4: corrupt input"); }
        src_pos += src_sz;
        have += dst_sz;
        if (src_sz == 0 && dst_sz == 0) break;
    }
    if (r->produced + (long long)have > r->max_out) {
        char m[160];
        snprintf(m, sizeof(m),
                 "unlz4: output exceeds the %lld byte limit "
                 "(decompression bomb?)", r->max_out);
        { SL_Z_DROP(out); return sl_z_err(m); }
    }
    r->produced += (long long)have;
    sl_bytes *b = sl_bytes_alloc((long long)have);
    if (have) memcpy(b->ptr, out, have);
    SL_Z_DROP(out);
    return sl_z_ok(b);
}

SL_API void sl_compress_lz4_reader_close(void *rv) {
    sl_lz4_reader *r = (sl_lz4_reader *)rv;
    if (!r) return;
    sl_rt_preempt_disable();
    if (r->dctx) LZ4F_freeDecompressionContext(r->dctx);
    r->dctx = NULL;
    free(r);
    sl_rt_preempt_enable();
}
#endif /* SLANG_COMPRESS_LZ4 */
