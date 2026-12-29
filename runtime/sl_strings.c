/* The 'strings' package: search, trim, case, split and join on `str`.
 *
 * slang's `str` is a NUL-terminated UTF-8 byte string (see ctype_of:
 * `const char *`). Every index here is a BYTE offset and the case
 * operations only touch A-Z / a-z -- doing better means a Unicode table
 * and a normalisation policy, which is a different project. Callers
 * working in other scripts should read these as byte operations,
 * because that is what they are.
 *
 * Allocation goes through sl_alloc, so every returned str is
 * collected like any other. Nothing here holds a pointer into its
 * input: a returned str is always a fresh copy, which is what lets a
 * caller keep a slice after the original goes out of scope.
 *
 * These are pure computation over memory slang already owns -- no
 * syscalls, no libc calls that allocate or lock -- so unlike sl_os.c
 * and sl_sql.c they need no preempt brackets. sl_strings_split, which
 * builds a list, also takes a checkpoint on entry. */

#ifndef SL_STRINGS_H
#include "sl_strings.h"
#endif

static char *sl_strings_dupn(const char *p, size_t n) {
    char *out = (char *)sl_alloc_uninit(n + 1);
    if (n) memcpy(out, p, n);
    out[n] = 0;
    return out;
}

/* Byte offset of `needle` in `hay` at or after 0, or -1.
 *
 * An empty needle is found at 0. That is the convention memmem, Go's
 * strings.Index and byteutil.find all use, and it is what makes
 * split(s, "") terminate rather than loop. */
SL_API long long sl_strings_find(const char *hay, const char *needle) {
    if (!hay || !needle) return -1;
    if (!*needle) return 0;
    const char *hit = strstr(hay, needle);
    return hit ? (long long)(hit - hay) : -1;
}

SL_API long long sl_strings_rfind(const char *hay, const char *needle) {
    if (!hay || !needle) return -1;
    size_t nl = strlen(needle);
    if (!nl) return (long long)strlen(hay);
    size_t hl = strlen(hay);
    if (nl > hl) return -1;
    for (size_t i = hl - nl + 1; i-- > 0;)
        if (!memcmp(hay + i, needle, nl))
            return (long long)i;
    return -1;
}

SL_API bool sl_strings_contains(const char *hay, const char *needle) {
    return sl_strings_find(hay, needle) >= 0;
}

/* strncmp stops at the end of either string, so a long `s` is not
 * measured to compare a short prefix: http's emit asks this of every
 * response header line, several times per line. */
SL_API bool sl_strings_has_prefix(const char *s, const char *p) {
    if (!s || !p) return false;
    return strncmp(s, p, strlen(p)) == 0;
}

SL_API bool sl_strings_has_suffix(const char *s, const char *p) {
    if (!s || !p) return false;
    size_t sl = strlen(s), pl = strlen(p);
    return sl >= pl && !memcmp(s + sl - pl, p, pl);
}

/* Non-overlapping occurrences, the same count split() would produce
   minus one. An empty needle counts len+1 times, matching find's
   empty-needle rule. */
SL_API long long sl_strings_count(const char *hay, const char *needle) {
    if (!hay || !needle) return 0;
    size_t nl = strlen(needle);
    if (!nl) return (long long)strlen(hay) + 1;
    long long n = 0;
    for (const char *p = hay; (p = strstr(p, needle)); p += nl)
        n++;
    return n;
}

/* Eight bytes at a time, each folded in with a multiply and an
 * xorshift, then a final avalanche (the murmur3 finaliser): a key that
 * differs in any byte lands on a different shard with even odds. Not a
 * cryptographic hash, and the word reads make it differ between little
 * and big endian -- for use inside one process only. */
SL_API long long sl_strings_hash(const char *s) {
    if (!s) return 0;
    size_t n = strlen(s);
    const unsigned char *p = (const unsigned char *)s;
    uint64_t h = 0x9E3779B97F4A7C15ull ^ (uint64_t)n;
    while (n >= 8) {
        uint64_t w;
        memcpy(&w, p, 8);
        h = (h ^ w) * 0xff51afd7ed558ccdull;
        h ^= h >> 32;
        p += 8;
        n -= 8;
    }
    uint64_t w = 0;
    memcpy(&w, p, n);
    h ^= w;
    h ^= h >> 33;
    h *= 0xff51afd7ed558ccdull;
    h ^= h >> 33;
    h *= 0xc4ceb9fe1a85ec53ull;
    h ^= h >> 33;
    return (long long)(h & 0x7fffffffffffffffull);
}

static int sl_strings_is_space(char c) {
    return c == ' ' || c == '\t' || c == '\r' || c == '\n';
}

/* s itself, for a function that found nothing to change: a str is never
 * written to, so the result can be the argument with one more reference. */
static char *sl_strings_same(const char *s) {
    sl_retain_str(s);
    return (char *)s;
}

/* s without its first `from` bytes, ending at `to`; n is its length. */
static char *sl_strings_cut(const char *s, size_t from, size_t to, size_t n) {
    if (from == 0 && to == n) return sl_strings_same(s);
    return sl_strings_dupn(s + from, to - from);
}

SL_API char *sl_strings_trim_start(const char *s) {
    if (!s) return sl_strings_dupn("", 0);
    size_t from = 0, n = strlen(s);
    while (from < n && sl_strings_is_space(s[from])) from++;
    return sl_strings_cut(s, from, n, n);
}

SL_API char *sl_strings_trim_end(const char *s) {
    if (!s) return sl_strings_dupn("", 0);
    size_t n = strlen(s), to = n;
    while (to && sl_strings_is_space(s[to - 1])) to--;
    return sl_strings_cut(s, 0, to, n);
}

SL_API char *sl_strings_trim(const char *s) {
    if (!s) return sl_strings_dupn("", 0);
    size_t from = 0, n = strlen(s), to = n;
    while (from < n && sl_strings_is_space(s[from])) from++;
    while (to > from && sl_strings_is_space(s[to - 1])) to--;
    return sl_strings_cut(s, from, to, n);
}

/* s with the letters lo..lo+25 moved by `by`. Looks for one 64 bytes at a
 * time, with no branch inside a block, so the C compiler can use vector
 * instructions: a long str with nothing to change is read once and not
 * copied. */
static char *sl_strings_recase(const char *s, char lo, int by) {
    if (!s) return sl_strings_dupn("", 0);
    size_t n = strlen(s), i = 0;
    for (;;) {
        size_t end = n - i > 64 ? i + 64 : n;
        unsigned hit = 0;
        for (size_t k = i; k < end; k++)
            hit |= (unsigned char)(s[k] - lo) < 26;
        if (hit) break;
        if (end == n) return sl_strings_same(s);
        i = end;
    }
    char *out = sl_strings_dupn(s, n);
    for (; i < n; i++)
        if ((unsigned char)(out[i] - lo) < 26) out[i] = (char)(out[i] + by);
    return out;
}

SL_API char *sl_strings_to_upper(const char *s) {
    return sl_strings_recase(s, 'a', 'A' - 'a');
}

SL_API char *sl_strings_to_lower(const char *s) {
    return sl_strings_recase(s, 'A', 'a' - 'A');
}

/* Bytes [start, end). Out-of-range indices CLAMP rather than panic:
 * slicing is how a caller narrows a string they just searched, and
 * find() returning -1 on the line above should not turn the next line
 * into a crash. A negative index counts from the end, so slice(s, -3, 0)
 * with end <= 0 meaning "to the end" would be ambiguous -- end <= start
 * after clamping is simply the empty string. */
SL_API char *sl_strings_slice(const char *s, long long start, long long end) {
    if (!s) return sl_strings_dupn("", 0);
    long long n = (long long)strlen(s);
    if (start < 0) start += n;
    if (end < 0) end += n;
    if (start < 0) start = 0;
    if (end > n) end = n;
    if (start >= n || end <= start) return sl_strings_dupn("", 0);
    return sl_strings_dupn(s + start, (size_t)(end - start));
}

SL_API char *sl_strings_repeat(const char *s, long long times) {
    if (!s || times <= 0) return sl_strings_dupn("", 0);
    size_t n = strlen(s);
    if (!n) return sl_strings_dupn("", 0);
    /* Refuse rather than wrap: a repeat count from a request body that
       overflows size_t would otherwise allocate a tiny buffer and then
       write past it. */
    if ((unsigned long long)times > (SIZE_MAX - 1) / n)
        sl_rt_error("strings.repeat: result would overflow", times,
                    (long long)n);
    size_t total = n * (size_t)times;
    char *out = (char *)sl_alloc(total + 1);
    for (long long i = 0; i < times; i++)
        memcpy(out + (size_t)i * n, s, n);
    out[total] = 0;
    return out;
}

SL_API char *sl_strings_replace(const char *s, const char *old,
                                const char *neu) {
    if (!s) return sl_strings_dupn("", 0);
    if (!old || !*old) return sl_strings_dupn(s, strlen(s));
    if (!neu) neu = "";
    size_t ol = strlen(old), nl = strlen(neu);
    long long hits = sl_strings_count(s, old);
    if (hits <= 0) return sl_strings_dupn(s, strlen(s));
    size_t total = strlen(s) + (size_t)hits * nl - (size_t)hits * ol;
    char *out = (char *)sl_alloc(total + 1);
    char *w = out;
    for (const char *p = s;;) {
        const char *hit = strstr(p, old);
        if (!hit) {
            size_t rest = strlen(p);
            memcpy(w, p, rest);
            w += rest;
            break;
        }
        memcpy(w, p, (size_t)(hit - p));
        w += hit - p;
        memcpy(w, neu, nl);
        w += nl;
        p = hit + ol;
    }
    *w = 0;
    return out;
}

/* Split on every occurrence of `sep`. Adjacent separators produce empty
 * elements, so the result always has count(s, sep) + 1 elements and
 * join(split(s, sep), sep) == s for any non-empty sep.
 *
 * An empty separator splits into single BYTES, not characters -- see
 * this file's header on why that distinction is deliberate.
 *
 * A checkpoint on entry (a yield point and a stack check), since it
 * allocates per piece; the list is owned by this frame until it is
 * returned. */
SL_API sl_arr *sl_strings_split(const char *s, const char *sep) {
    sl_arr *out = sl_arr_new(sizeof(char *), SL_ELEM_RC);
    if (!s) return out;
    sl_rt_checkpoint();
    if (!sep || !*sep) {
        for (const char *p = s; *p; p++) {
            char *one = sl_strings_dupn(p, 1);
            sl_arr_push(out, &one, sizeof(char *));
        }
    } else {
        size_t sl = strlen(sep);
        const char *p = s;
        for (;;) {
            const char *hit = strstr(p, sep);
            if (!hit) {
                char *last = sl_strings_dupn(p, strlen(p));
                sl_arr_push(out, &last, sizeof(char *));
                break;
            }
            char *piece = sl_strings_dupn(p, (size_t)(hit - p));
            sl_arr_push(out, &piece, sizeof(char *));
            p = hit + sl;
        }
    }
    return out;
}

SL_API char *sl_strings_join(sl_arr *parts, const char *sep) {
    if (!parts || parts->len <= 0) return sl_strings_dupn("", 0);
    if (!sep) sep = "";
    size_t sepl = strlen(sep), total = 0;
    const char **items = (const char **)parts->data;
    for (long long i = 0; i < parts->len; i++)
        total += items[i] ? strlen(items[i]) : 0;
    total += sepl * (size_t)(parts->len - 1);
    char *out = (char *)sl_alloc(total + 1);
    char *w = out;
    for (long long i = 0; i < parts->len; i++) {
        if (i && sepl) { memcpy(w, sep, sepl); w += sepl; }
        if (items[i]) {
            size_t n = strlen(items[i]);
            memcpy(w, items[i], n);
            w += n;
        }
    }
    *w = 0;
    return out;
}

/* The bytes counterpart of strings.join: one allocation for the result,
 * one copy of each piece. A list element is never NULL for [bytes]
 * built by the language, but the check costs nothing and a native
 * function should not trust its caller's list. */
/* One allocation for a str made from a byte range, where
   `to_str(b[lo..hi])` costs two: the slice, then the str built from it.
   Bounds are clamped the way strings.slice clamps, and a negative index
   counts from the end, so a caller cannot read outside the buffer. */
SL_API char *sl_strings_from_bytes(sl_bytes *b, long long lo, long long hi) {
    long long n = b ? b->len : 0;
    if (lo < 0) lo += n;
    if (hi < 0) hi += n;
    if (lo < 0) lo = 0;
    if (hi > n) hi = n;
    if (!b || lo >= n || hi <= lo) return sl_strings_dupn("", 0);
    return sl_str_from_n(b->ptr + lo, (size_t)(hi - lo));
}

/* from_bytes, lowercasing ASCII during the copy. */
SL_API char *sl_strings_from_bytes_lower(sl_bytes *b, long long lo,
                                         long long hi) {
    long long n = b ? b->len : 0;
    if (lo < 0) lo += n;
    if (hi < 0) hi += n;
    if (lo < 0) lo = 0;
    if (hi > n) hi = n;
    if (!b || lo >= n || hi <= lo) return sl_strings_dupn("", 0);
    char *out = sl_str_from_n(b->ptr + lo, (size_t)(hi - lo));
    for (long long i = 0; out[i]; i++) {
        if (out[i] >= 'A' && out[i] <= 'Z') out[i] = (char)(out[i] + 32);
    }
    return out;
}

/* One allocation for a str made from a wire range, where
   `to_str(w[lo..hi])` on a wire slice costs the slice view plus the
   str. Bounds clamp like strings.slice; negative counts from the end. */
SL_API char *sl_strings_from_wire(sl_wire w, long long lo, long long hi) {
    long long n = w.len;
    if (lo < 0) lo += n;
    if (hi < 0) hi += n;
    if (lo < 0) lo = 0;
    if (hi > n) hi = n;
    if (lo >= n || hi <= lo) return sl_strings_dupn("", 0);
    return sl_str_from_n(w.ptr + lo, (size_t)(hi - lo));
}

/* from_wire, lowercasing ASCII during the copy. */
SL_API char *sl_strings_from_wire_lower(sl_wire w, long long lo,
                                         long long hi) {
    long long n = w.len;
    if (lo < 0) lo += n;
    if (hi < 0) hi += n;
    if (lo < 0) lo = 0;
    if (hi > n) hi = n;
    if (lo >= n || hi <= lo) return sl_strings_dupn("", 0);
    char *out = sl_str_from_n(w.ptr + lo, (size_t)(hi - lo));
    for (long long i = 0; out[i]; i++) {
        if (out[i] >= 'A' && out[i] <= 'Z') out[i] = (char)(out[i] + 32);
    }
    return out;
}

/* See pkg_strings/sigs.c for the contract. `block` is CRLF-separated
 * "name: value" lines with no blank-line terminator (the http package's
 * own scan already validated that shape before this is ever called, and
 * strips the terminator when it slices the block out) -- so a line with
 * no CRLF ahead of it only happens at true end-of-block, which the outer
 * loop condition already guards. */
SL_API long long sl_strings_find_field(sl_bytes *block, const char *name) {
    if (!block || !name)
        return -1;
    size_t namelen = strlen(name);
    unsigned char *p = block->ptr;
    long long n = block->len;
    long long result = -1;
    long long i = 0;
    while (i < n) {
        long long line_start = i;
        long long j = i;
        while (j + 1 < n && !(p[j] == '\r' && p[j + 1] == '\n'))
            j++;
        long long line_end = (j + 1 < n) ? j : n;
        long long colon = -1;
        for (long long k = line_start; k < line_end; k++) {
            if (p[k] == ':') {
                colon = k;
                break;
            }
        }
        if (colon > line_start) {
            long long here_len = colon - line_start;
            if ((size_t)here_len == namelen) {
                int match = 1;
                for (size_t m = 0; m < namelen; m++) {
                    unsigned char c = p[line_start + m];
                    unsigned char w = (unsigned char)name[m];
                    if (c >= 'A' && c <= 'Z')
                        c = (unsigned char)(c + 32);
                    if (w >= 'A' && w <= 'Z')
                        w = (unsigned char)(w + 32);
                    if (c != w) {
                        match = 0;
                        break;
                    }
                }
                if (match)
                    result = colon + 1; /* last match wins; keep scanning */
            }
        }
        if (line_end >= n)
            break;
        i = line_end + 2;
    }
    return result;
}

SL_API sl_bytes *sl_strings_join_bytes(sl_arr *parts, sl_bytes *sep) {
    long long n = parts ? parts->len : 0;
    sl_bytes **items = parts ? (sl_bytes **)parts->data : NULL;
    long long sepl = sep ? sep->len : 0;
    long long total = 0;
    for (long long i = 0; i < n; i++)
        total += items[i] ? items[i]->len : 0;
    if (n > 1) total += sepl * (n - 1);
    sl_bytes *r = sl_bytes_alloc(total);
    unsigned char *w = r->ptr;
    for (long long i = 0; i < n; i++) {
        if (i && sepl) {
            memcpy(w, sep->ptr, (size_t)sepl);
            w += sepl;
        }
        if (items[i] && items[i]->len) {
            memcpy(w, items[i]->ptr, (size_t)items[i]->len);
            w += items[i]->len;
        }
    }
    return r;
}

/* Zeroed bytes of exactly n bytes: one header plus one buffer, where
 * sizing via strings.repeat + to_bytes costs a throwaway str of the
 * same size first. http.serialize_sized uses this for its exact-sized
 * response buffer; memset (not a loop) because the fill pass
 * overwrites every byte anyway and calloc's zeroing is free next to
 * the allocation it already pays. Negative reads as 0, matching
 * strings.repeat's own clamp. */
SL_API sl_bytes *sl_strings_bytes_zero(long long n) {
    if (n < 0) n = 0;
    sl_bytes *r = sl_bytes_alloc(n); /* allocation is zeroed */
    return r;
}

/* src[from..to] written over dst from offset at, returning at + (to -
 * from): the offset just past it, which is where a writer puts its next
 * byte. The loop it replaces, `dst[at + i] = src[from + i]`, pays a
 * bounds check on each side and a scheduler poll for every byte; codecs and
 * buffer writers spend most of their time there. This is one memmove.
 *
 * The result is the byte-by-byte forward copy, overlap included. When
 * src is dst and the source starts earlier, inside the range being
 * written (an LZ77 match: lz4, snappy, zstd), that copy repeats the
 * first at - from bytes over and over, which memmove would not do. The
 * repeat is built by doubling: after the first period every further
 * memcpy copies from the part already written, at an offset that is a
 * multiple of the period, and never overlaps itself.
 *
 * Ranges are checked, not clamped: a range outside either buffer is the
 * same mistake as an index outside it, and stops the program the same
 * way. A leaf (native_is_leaf): it allocates nothing and calls nothing
 * that can, and the bytes it writes hold no pointers, so nothing is
 * retained or released. */
SL_API long long sl_strings_copy_into(sl_bytes *dst, long long at,
                                      sl_bytes *src, long long from,
                                      long long to) {
    long long sn = src ? src->len : 0;
    long long dn = dst ? dst->len : 0;
    if (from < 0 || from > sn)
        sl_rt_error("copy_into: source start out of bounds", from, sn);
    if (to < from || to > sn)
        sl_rt_error("copy_into: source end out of bounds", to, sn);
    long long k = to - from;
    if (at < 0 || at > dn)
        sl_rt_error("copy_into: destination start out of bounds", at, dn);
    if (k > dn - at)
        sl_rt_error("copy_into: destination end out of bounds", at + k, dn);
    if (k == 0)
        return at;
    unsigned char *d = dst->ptr + at;
    const unsigned char *s = src->ptr + from;
    if (d > s && d < s + k) {
        size_t period = (size_t)(d - s);
        size_t n = (size_t)k;
        memcpy(d, s, period);
        size_t done = period;
        while (done < n) {
            size_t c = n - done < done ? n - done : done;
            memcpy(d + done, d, c);
            done += c;
        }
        return at + k;
    }
    memmove(d, s, (size_t)k);
    return at + k;
}

/* Shortest round-trip: try 1..17 significant digits and keep the first
 * that strtod reads back as the same double. 17 always succeeds for an
 * IEEE double. NaN and the infinities use the spellings Postgres and
 * JavaScript accept, since printf's "nan"/"inf" parse nowhere useful.
 * snprintf/strtod are bracketed: both can take locale locks (see
 * sl_str_from_int's comment in sl_containers.c). */
SL_API char *sl_strings_from_float(double x) {
    if (x != x) return sl_strdup("NaN");
    if (x > 1.7976931348623157e308) return sl_strdup("Infinity");
    if (x < -1.7976931348623157e308) return sl_strdup("-Infinity");
    char buf[40];
    sl_rt_preempt_disable();
    for (int prec = 1; prec <= 17; prec++) {
        snprintf(buf, sizeof(buf), "%.*g", prec, x);
        if (strtod(buf, NULL) == x) break;
    }
    sl_rt_preempt_enable();
    return sl_strdup(buf);
}

/* ---- escaping for HTML and JavaScript --------------------------------
 *
 * Both scan once with a 256-entry class table and, when nothing needs
 * escaping (the common case for names, ids and prose), return the input
 * itself: a str is immutable, so handing back the same pointer is a
 * copy in every way that matters and costs no allocation. Otherwise the
 * output is sized exactly by a first pass and written in a second, one
 * allocation. stdlib/template escapes every action through these. */

/* 0: as is; else the index of the replacement in sl_html_rep. */
static const unsigned char sl_html_class[256] = {
    ['&'] = 1, ['<'] = 2, ['>'] = 3, ['"'] = 4, ['\''] = 5,
};
static const char *const sl_html_rep[] = {"", "&amp;", "&lt;", "&gt;", "&#34;", "&#39;"};
static const unsigned char sl_html_len[] = {0, 5, 4, 4, 5, 5};

/* & < > " ' as character references -- the five that can end text, a
 * tag or a quoted attribute value of either quote. Numeric forms for the
 * quotes, which every HTML version and XML read alike. */
SL_API char *sl_strings_escape_html(const char *s) {
    if (!s) return sl_strings_dupn("", 0);
    const unsigned char *p = (const unsigned char *)s;
    size_t n = 0, extra = 0;
    for (; p[n]; n++) {
        unsigned char k = sl_html_class[p[n]];
        if (k) extra += (size_t)sl_html_len[k] - 1;
    }
    if (!extra) {
        sl_retain_str((void *)s);
        return (char *)s;
    }
    char *out = (char *)sl_alloc_uninit(n + extra + 1);
    char *w = out;
    size_t run = 0;
    for (size_t i = 0; i < n; i++) {
        unsigned char k = sl_html_class[p[i]];
        if (!k) continue;
        if (i > run) {
            memcpy(w, s + run, i - run);
            w += i - run;
        }
        memcpy(w, sl_html_rep[k], sl_html_len[k]);
        w += sl_html_len[k];
        run = i + 1;
    }
    if (n > run) {
        memcpy(w, s + run, n - run);
        w += n - run;
    }
    /* the two passes must agree, or the write above overran */
    if ((size_t)(w - out) != n + extra)
        sl_rt_error("internal: escape_html sized its output wrongly", (long long)(w - out),
                    (long long)(n + extra));
    *w = 0;
    return out;
}

/* Bytes that escape_js rewrites: 1 a short escape (\\ \n \r \t \b \f),
 * 2 a \u00XX escape. */
static unsigned char sl_js_class(unsigned char c) {
    if (c < 0x20) return (c == '\n' || c == '\r' || c == '\t' || c == '\b' || c == '\f') ? 1 : 2;
    switch (c) {
    case '\\': return 1;
    case '"': case '\'': case '`': case '$': case '<': case '>': case '&': return 2;
    default: return 0;
    }
}

/* The text as the inside of a JavaScript string literal, safe whatever
 * the quotes around it (' " or `), inside <script> and inside an HTML
 * attribute: quotes, backquote and $ (a template literal's ${), < > &
 * (so it cannot close the script or start a character reference), the
 * controls, and U+2028/U+2029 (line terminators in older JavaScript)
 * become escapes; everything else is copied as is. */
SL_API char *sl_strings_escape_js(const char *s) {
    if (!s) return sl_strings_dupn("", 0);
    const unsigned char *p = (const unsigned char *)s;
    size_t n = 0, outn = 0;
    for (; p[n]; n++) {
        unsigned char k = sl_js_class(p[n]);
        if (k == 1) outn += 2;
        else if (k == 2) outn += 6;
        else if (p[n] == 0xE2 && p[n + 1] == 0x80 && (p[n + 2] == 0xA8 || p[n + 2] == 0xA9)) {
            /* the 3-byte sequence becomes 6 bytes: count 6 here and skip
               its last two bytes */
            outn += 6;
            n += 2;
        } else outn += 1;
    }
    if (outn == n) {
        sl_retain_str((void *)s);
        return (char *)s;
    }
    static const char hex[] = "0123456789abcdef";
    char *out = (char *)sl_alloc_uninit(outn + 1);
    char *w = out;
    for (size_t i = 0; i < n; i++) {
        unsigned char c = p[i];
        unsigned char k = sl_js_class(c);
        if (k == 1) {
            *w++ = '\\';
            *w++ = c == '\n' ? 'n' : c == '\r' ? 'r' : c == '\t' ? 't' : c == '\b' ? 'b' : c == '\f' ? 'f' : '\\';
        } else if (k == 2) {
            memcpy(w, "\\u00", 4);
            w[4] = hex[c >> 4];
            w[5] = hex[c & 15];
            w += 6;
        } else if (c == 0xE2 && p[i + 1] == 0x80 && (p[i + 2] == 0xA8 || p[i + 2] == 0xA9)) {
            memcpy(w, p[i + 2] == 0xA8 ? "\\u2028" : "\\u2029", 6);
            w += 6;
            i += 2;
        } else {
            *w++ = (char)c;
        }
    }
    /* the two passes must agree, or the writes above overran */
    if ((size_t)(w - out) != outn)
        sl_rt_error("internal: escape_js sized its output wrongly", (long long)(w - out),
                    (long long)outn);
    *w = 0;
    return out;
}
