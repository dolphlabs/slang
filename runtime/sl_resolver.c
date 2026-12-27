/* Non-blocking DNS wire protocol, resolv.conf/hosts/nsswitch parsing,
 * TTL + RFC 2308 negative cache, and RFC 8305 Happy Eyeballs helpers.
 * Included directly before sl_net.c in generated programs (and by
 * tests/runtime/test_resolver.c in standalone builds).
 *
 * Pure C11 with zero OpenSSL and zero slang runtime dependencies. Any helper
 * below that allocates or takes a mutex (sl_res_hosts_*, sl_res_cache_*,
 * sl_res_rand16) must be called under sl_rt_preempt_disable/enable from
 * runtime tasks. */

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <pthread.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <unistd.h>
#if defined(__linux__)
#include <sys/random.h>
#endif

#define SL_RES_MAX_ADDRS 16
#define SL_RES_MAX_SERVERS 8
#define SL_RES_MAX_SEARCH 6
#define SL_RES_MAX_NAME 253
#define SL_RES_NAME_BUF 256
#define SL_RES_UDP_SIZE 1232
#define SL_RES_MAX_TTL 3600U
#define SL_RES_MAX_CHAIN 8
#define SL_RES_MAX_RECORDS 4096
#define SL_RES_CACHE_CAP 2048

#define SL_RES_QTYPE_A 1U
#define SL_RES_QTYPE_CNAME 5U
#define SL_RES_QTYPE_SOA 6U
#define SL_RES_QTYPE_AAAA 28U
#define SL_RES_QTYPE_OPT 41U

#define SL_RES_RCODE_NOERROR 0
#define SL_RES_RCODE_FORMERR 1
#define SL_RES_RCODE_SERVFAIL 2
#define SL_RES_RCODE_NXDOMAIN 3
#define SL_RES_RCODE_NOTIMP 4
#define SL_RES_RCODE_REFUSED 5

typedef struct {
    int family; /* AF_INET or AF_INET6 */
    uint8_t addr[16];
} sl_res_ip;

typedef struct {
    sl_res_ip ip;
    uint16_t port; /* host byte order */
} sl_res_server;

typedef struct {
    sl_res_server servers[SL_RES_MAX_SERVERS];
    int nservers;
    char search[SL_RES_MAX_SEARCH][SL_RES_NAME_BUF];
    int nsearch;
    int ndots;
    int timeout_ms;
    int attempts;
    int rotate;
    int has_resolv_servers;
    int nss_use_os;
} sl_res_cfg;

typedef struct {
    char name[SL_RES_NAME_BUF];
    sl_res_ip ips[SL_RES_MAX_ADDRS];
    int nips;
} sl_res_host_entry;

typedef struct {
    sl_res_host_entry *entries;
    size_t len;
    size_t cap;
} sl_res_hosts;

typedef struct {
    int rcode;
    int truncated;
    int nips;
    sl_res_ip ips[SL_RES_MAX_ADDRS];
    uint32_t min_ttl;
    int has_ttl;
    int has_soa;
    uint32_t soa_neg_ttl;
    int has_cname;
    char cname[SL_RES_NAME_BUF];
} sl_res_reply;

typedef struct {
    int used;
    char name[SL_RES_NAME_BUF];
    uint16_t qtype;
    int rcode;
    int nips;
    sl_res_ip ips[SL_RES_MAX_ADDRS];
    int has_cname;
    char cname[SL_RES_NAME_BUF];
    long long expires_ns;
} sl_res_cache_entry;

typedef struct {
    pthread_mutex_t mu;
    sl_res_cache_entry *slots;
    size_t cap;
    size_t count;
} sl_res_cache;

static uint16_t sl_res_get16(const uint8_t *p) {
    return (uint16_t)(((uint16_t)p[0] << 8) | (uint16_t)p[1]);
}

static uint32_t sl_res_get32(const uint8_t *p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

static void sl_res_put16(uint8_t *p, uint16_t v) {
    p[0] = (uint8_t)(v >> 8);
    p[1] = (uint8_t)(v & 0xffU);
}

static uint16_t sl_res_rand16(void) {
    uint16_t v = 0;
#if defined(__APPLE__) || defined(__FreeBSD__) || defined(__OpenBSD__) || \
    defined(__NetBSD__) || defined(__DragonFly__)
    arc4random_buf(&v, sizeof(v));
    return v;
#elif defined(__linux__)
    for (;;) {
        ssize_t r = getrandom(&v, sizeof(v), 0);
        if (r == (ssize_t)sizeof(v)) return v;
        if (r < 0 && errno == EINTR) continue;
        break;
    }
#endif
#ifdef O_CLOEXEC
    int fd = open("/dev/urandom", O_RDONLY | O_CLOEXEC);
#else
    int fd = open("/dev/urandom", O_RDONLY);
#endif
    if (fd >= 0) {
#ifdef FD_CLOEXEC
        fcntl(fd, F_SETFD, FD_CLOEXEC);
#endif
        size_t off = 0;
        while (off < sizeof(v)) {
            ssize_t r = read(fd, ((uint8_t *)&v) + off, sizeof(v) - off);
            if (r > 0) {
                off += (size_t)r;
                continue;
            }
            if (r < 0 && errno == EINTR) continue;
            break;
        }
        close(fd);
    }
    return v;
}

static int sl_res_label_byte_ok(unsigned char c) {
    return c > 0x20U && c < 0x7fU && c != '.';
}

static unsigned char sl_res_tolower_ascii(unsigned char c) {
    if (c >= 'A' && c <= 'Z') return (unsigned char)(c + ('a' - 'A'));
    return c;
}

static int sl_res_canonical_name(const char *in, char *out, size_t cap) {
    if (!in || !out || cap < 2) return -1;
    size_t n = strlen(in);
    if (n == 0) return -1;
    if (in[n - 1] == '.') n--;
    if (n == 0 || n > SL_RES_MAX_NAME || n >= cap) return -1;
    size_t label_len = 0;
    for (size_t i = 0; i < n; i++) {
        unsigned char c = (unsigned char)in[i];
        if (c == '.') {
            if (label_len == 0 || label_len > 63) return -1;
            out[i] = '.';
            label_len = 0;
            continue;
        }
        if (!sl_res_label_byte_ok(c)) return -1;
        label_len++;
        if (label_len > 63) return -1;
        out[i] = (char)sl_res_tolower_ascii(c);
    }
    if (label_len == 0) return -1;
    out[n] = '\0';
    return 0;
}

static int sl_res_read_name(const uint8_t *pkt, size_t len, size_t pos,
                            char *out, size_t out_cap, size_t *next_pos) {
    if (!pkt || !out || out_cap == 0) return -1;
    size_t cur = pos;
    size_t after = (size_t)-1;
    size_t out_len = 0;
    size_t wire_total = 0;

    for (;;) {
        if (cur >= len) return -1;
        uint8_t l = pkt[cur];
        if (l == 0) {
            if (after == (size_t)-1) after = cur + 1;
            break;
        }
        if ((l & 0xc0U) == 0xc0U) {
            if (cur + 1 >= len) return -1;
            size_t ptr = (((size_t)(l & 0x3fU)) << 8) | (size_t)pkt[cur + 1];
            if (after == (size_t)-1) after = cur + 2;
            /* Strictly point backwards so compression loops are impossible. */
            if (ptr >= cur) return -1;
            cur = ptr;
            continue;
        }
        if ((l & 0xc0U) != 0) return -1;
        size_t llen = (size_t)l;
        if (cur + 1 + llen > len) return -1;
        wire_total += llen + 1;
        if (wire_total > 254) return -1;
        if (out_len > 0) {
            if (out_len + 1 >= out_cap) return -1;
            out[out_len++] = '.';
        }
        if (out_len + llen >= out_cap) return -1;
        for (size_t i = 0; i < llen; i++) {
            unsigned char c = pkt[cur + 1 + i];
            if (!sl_res_label_byte_ok(c)) return -1;
            out[out_len++] = (char)sl_res_tolower_ascii(c);
        }
        cur += 1 + llen;
    }
    out[out_len] = '\0';
    if (next_pos) *next_pos = after;
    return 0;
}

static int sl_res_encode_name(const char *canon, uint8_t *buf, size_t cap,
                              size_t *written) {
    if (!canon || !buf || !written) return -1;
    size_t n = strlen(canon);
    if (n == 0) {
        if (cap < 1) return -1;
        buf[0] = 0;
        *written = 1;
        return 0;
    }
    if (n > SL_RES_MAX_NAME || n + 2 > cap) return -1;
    size_t pos = 0;
    size_t i = 0;
    while (i < n) {
        size_t start = i;
        while (i < n && canon[i] != '.') {
            if (!sl_res_label_byte_ok((unsigned char)canon[i])) return -1;
            i++;
        }
        size_t llen = i - start;
        if (llen == 0 || llen > 63) return -1;
        buf[pos++] = (uint8_t)llen;
        for (size_t j = 0; j < llen; j++) {
            buf[pos++] = sl_res_tolower_ascii((unsigned char)canon[start + j]);
        }
        if (i < n && canon[i] == '.') i++;
    }
    buf[pos++] = 0;
    *written = pos;
    return 0;
}

static int sl_res_encode_query(uint16_t id, const char *canon, uint16_t qtype,
                               uint8_t *buf, size_t cap) {
    if (!canon || !buf || cap < 27) return -1;
    memset(buf, 0, 12);
    sl_res_put16(buf + 0, id);
    sl_res_put16(buf + 2, 0x0100U); /* RD=1 */
    sl_res_put16(buf + 4, 1U);      /* QDCOUNT=1 */
    sl_res_put16(buf + 10, 1U);     /* ARCOUNT=1 (EDNS0 OPT) */

    size_t off = 12;
    size_t nlen = 0;
    if (sl_res_encode_name(canon, buf + off, cap - off, &nlen) != 0) return -1;
    off += nlen;
    if (off + 4 + 11 > cap) return -1;
    sl_res_put16(buf + off + 0, qtype);
    sl_res_put16(buf + off + 2, 1U); /* CLASS IN */
    off += 4;

    /* EDNS0 OPT pseudo-RR (RFC 6891). */
    buf[off++] = 0x00U;
    sl_res_put16(buf + off, SL_RES_QTYPE_OPT);
    sl_res_put16(buf + off + 2, SL_RES_UDP_SIZE);
    memset(buf + off + 4, 0, 4); /* ext RCODE + version + DO=0 */
    sl_res_put16(buf + off + 8, 0U);
    off += 10;
    return (int)off;
}

static uint32_t sl_res_clamp_ttl(uint32_t raw) {
    /* RFC 2181 §8: high bit set means zero. */
    if ((raw & 0x80000000U) != 0U) return 0U;
    return raw;
}

static void sl_res_reply_add_ip(sl_res_reply *out, int family,
                                const uint8_t *raw, uint32_t ttl) {
    size_t alen = family == AF_INET ? 4U : 16U;
    if (!out->has_ttl || ttl < out->min_ttl) {
        out->min_ttl = ttl;
        out->has_ttl = 1;
    }
    for (int i = 0; i < out->nips; i++) {
        if (out->ips[i].family == family &&
            memcmp(out->ips[i].addr, raw, alen) == 0) {
            return;
        }
    }
    if (out->nips >= SL_RES_MAX_ADDRS) return;
    sl_res_ip *dst = &out->ips[out->nips++];
    dst->family = family;
    memset(dst->addr, 0, sizeof(dst->addr));
    memcpy(dst->addr, raw, alen);
}

static int sl_res_decode_reply(const uint8_t *pkt, size_t len,
                               uint16_t expected_id, const char *expected_name,
                               uint16_t expected_qtype, sl_res_reply *out) {
    if (!pkt || !expected_name || !out || len < 12) return -1;
    memset(out, 0, sizeof(*out));
    uint16_t id = sl_res_get16(pkt + 0);
    uint16_t flags = sl_res_get16(pkt + 2);
    if (id != expected_id || (flags & 0x8000U) == 0) return -1;

    uint16_t qd = sl_res_get16(pkt + 4);
    uint16_t an = sl_res_get16(pkt + 6);
    uint16_t ns = sl_res_get16(pkt + 8);
    uint16_t ar = sl_res_get16(pkt + 10);
    if ((uint32_t)qd + (uint32_t)an + (uint32_t)ns + (uint32_t)ar >
        SL_RES_MAX_RECORDS) {
        return -1;
    }
    if (qd != 1) return -1;

    char canon_exp[SL_RES_NAME_BUF];
    if (sl_res_canonical_name(expected_name, canon_exp, sizeof(canon_exp)) != 0)
        return -1;

    char namebuf[SL_RES_NAME_BUF];
    size_t pos = 12;
    if (sl_res_read_name(pkt, len, pos, namebuf, sizeof(namebuf), &pos) != 0)
        return -1;
    if (pos + 4 > len) return -1;
    uint16_t qtype = sl_res_get16(pkt + pos);
    uint16_t qclass = sl_res_get16(pkt + pos + 2);
    pos += 4;
    if (strcasecmp(namebuf, canon_exp) != 0 || qtype != expected_qtype ||
        qclass != 1U) {
        return -1;
    }

    out->rcode = (int)(flags & 0x0fU);
    out->truncated = (flags & 0x0200U) != 0;
    if (out->truncated) return 0;

    /* Pass 1: validate all Answer and Authority RRs and record SOA neg TTL. */
    size_t an_start = pos;
    for (uint16_t i = 0; i < an; i++) {
        if (sl_res_read_name(pkt, len, pos, namebuf, sizeof(namebuf), &pos) != 0)
            return -1;
        if (pos + 10 > len) return -1;
        uint16_t rtype = sl_res_get16(pkt + pos);
        uint16_t rclass = sl_res_get16(pkt + pos + 2);
        uint16_t rdlen = sl_res_get16(pkt + pos + 8);
        pos += 10;
        if (pos + rdlen > len) return -1;
        if (rclass == 1U) {
            if (rtype == SL_RES_QTYPE_A && rdlen != 4U) return -1;
            if (rtype == SL_RES_QTYPE_AAAA && rdlen != 16U) return -1;
            if (rtype == SL_RES_QTYPE_CNAME) {
                size_t cnext = 0;
                char cname[SL_RES_NAME_BUF];
                if (sl_res_read_name(pkt, len, pos, cname, sizeof(cname),
                                     &cnext) != 0 ||
                    cnext != pos + rdlen) {
                    return -1;
                }
            }
        }
        pos += rdlen;
    }
    size_t ns_start = pos;
    for (uint16_t i = 0; i < ns; i++) {
        if (sl_res_read_name(pkt, len, pos, namebuf, sizeof(namebuf), &pos) != 0)
            return -1;
        if (pos + 10 > len) return -1;
        uint16_t rtype = sl_res_get16(pkt + pos);
        uint16_t rclass = sl_res_get16(pkt + pos + 2);
        uint32_t ttl = sl_res_clamp_ttl(sl_res_get32(pkt + pos + 4));
        uint16_t rdlen = sl_res_get16(pkt + pos + 8);
        pos += 10;
        if (pos + rdlen > len) return -1;
        if (rclass == 1U && rtype == SL_RES_QTYPE_SOA) {
            size_t sp = pos;
            char soa_tmp[SL_RES_NAME_BUF];
            if (sl_res_read_name(pkt, len, sp, soa_tmp, sizeof(soa_tmp), &sp) !=
                    0 ||
                sl_res_read_name(pkt, len, sp, soa_tmp, sizeof(soa_tmp), &sp) !=
                    0 ||
                sp + 20U != pos + rdlen) {
                return -1;
            }
            uint32_t minimum = sl_res_get32(pkt + sp + 16U);
            uint32_t neg_ttl = ttl < minimum ? ttl : minimum;
            if (!out->has_soa || neg_ttl < out->soa_neg_ttl) {
                out->has_soa = 1;
                out->soa_neg_ttl = neg_ttl;
            }
        }
        pos += rdlen;
    }
    (void)ns_start;

    /* Pass 2: follow CNAME hops present in the answer section, up to 8. */
    char cur[SL_RES_NAME_BUF];
    memcpy(cur, canon_exp, strlen(canon_exp) + 1);
    int hopped_from_orig = 0;
    for (int hop = 0; hop <= SL_RES_MAX_CHAIN; hop++) {
        size_t ap = an_start;
        char next_cname[SL_RES_NAME_BUF];
        next_cname[0] = '\0';
        uint32_t cname_ttl = 0;
        int saw_cname = 0;

        for (uint16_t i = 0; i < an; i++) {
            size_t next_rr = 0;
            if (sl_res_read_name(pkt, len, ap, namebuf, sizeof(namebuf), &ap) !=
                0)
                return -1;
            uint16_t rtype = sl_res_get16(pkt + ap);
            uint16_t rclass = sl_res_get16(pkt + ap + 2);
            uint32_t ttl = sl_res_clamp_ttl(sl_res_get32(pkt + ap + 4));
            uint16_t rdlen = sl_res_get16(pkt + ap + 8);
            ap += 10;
            next_rr = ap + rdlen;

            if (rclass == 1U && strcasecmp(namebuf, cur) == 0) {
                if (rtype == expected_qtype) {
                    if (rtype == SL_RES_QTYPE_A) {
                        sl_res_reply_add_ip(out, AF_INET, pkt + ap, ttl);
                    } else if (rtype == SL_RES_QTYPE_AAAA) {
                        sl_res_reply_add_ip(out, AF_INET6, pkt + ap, ttl);
                    }
                } else if (rtype == SL_RES_QTYPE_CNAME && !saw_cname) {
                    if (sl_res_read_name(pkt, len, ap, next_cname,
                                         sizeof(next_cname), NULL) == 0 &&
                        next_cname[0] != '\0') {
                        saw_cname = 1;
                        cname_ttl = ttl;
                    }
                }
            }
            ap = next_rr;
        }
        if (out->nips > 0) break;
        if (!saw_cname || strcasecmp(next_cname, cur) == 0) break;
        if (!out->has_ttl || cname_ttl < out->min_ttl) {
            out->min_ttl = cname_ttl;
            out->has_ttl = 1;
        }
        memcpy(cur, next_cname, strlen(next_cname) + 1);
        hopped_from_orig = 1;
    }

    if (out->nips == 0 && hopped_from_orig && cur[0] != '\0') {
        out->has_cname = 1;
        memcpy(out->cname, cur, strlen(cur) + 1);
    }
    return 0;
}

static int sl_res_parse_ip_str(const char *s, sl_res_ip *out) {
    if (!s || !out || s[0] == '\0') return 0;
    struct in_addr a4;
    if (inet_pton(AF_INET, s, &a4) == 1) {
        out->family = AF_INET;
        memset(out->addr, 0, sizeof(out->addr));
        memcpy(out->addr, &a4, 4U);
        return 1;
    }
    struct in6_addr a6;
    if (inet_pton(AF_INET6, s, &a6) == 1) {
        out->family = AF_INET6;
        memcpy(out->addr, &a6, 16U);
        return 1;
    }
    return 0;
}

static int sl_res_is_space(unsigned char c) {
    return c == ' ' || c == '\t' || c == '\r';
}

static int sl_res_parse_uint_range(const char *s, size_t n, int lo, int hi,
                                   int fallback) {
    if (!s || n == 0) return fallback;
    long v = 0;
    for (size_t i = 0; i < n; i++) {
        if (s[i] < '0' || s[i] > '9') return fallback;
        v = v * 10L + (long)(s[i] - '0');
        if (v > 1000000L) return hi;
    }
    if (v < lo) return lo;
    if (v > hi) return hi;
    return (int)v;
}

static void sl_res_cfg_defaults(sl_res_cfg *cfg) {
    memset(cfg, 0, sizeof(*cfg));
    cfg->ndots = 1;
    cfg->timeout_ms = 5000;
    cfg->attempts = 2;
    cfg->rotate = 0;
    cfg->has_resolv_servers = 0;
    cfg->nss_use_os = 0;
    /* Default fallback nameserver list matches glibc/Go conventions. */
    sl_res_parse_ip_str("127.0.0.1", &cfg->servers[0].ip);
    cfg->servers[0].port = 53U;
    sl_res_parse_ip_str("::1", &cfg->servers[1].ip);
    cfg->servers[1].port = 53U;
    cfg->nservers = 2;
}

static void sl_res_parse_resolv_conf(const char *text, sl_res_cfg *cfg) {
    sl_res_cfg_defaults(cfg);
    if (!text) return;

    sl_res_server parsed_servers[SL_RES_MAX_SERVERS];
    int nparsed = 0;

    const char *p = text;
    while (*p) {
        const char *nl = strchr(p, '\n');
        size_t line_len = nl ? (size_t)(nl - p) : strlen(p);
        const char *end = p + line_len;
        for (const char *c = p; c < end; c++) {
            if (*c == '#' || *c == ';') {
                end = c;
                break;
            }
        }
        /* Tokenize whitespace-delimited fields on this line. */
        const char *toks[32];
        size_t tlens[32];
        int ntok = 0;
        const char *q = p;
        while (q < end && ntok < 32) {
            while (q < end && sl_res_is_space((unsigned char)*q)) q++;
            if (q >= end) break;
            const char *ts = q;
            while (q < end && !sl_res_is_space((unsigned char)*q)) q++;
            toks[ntok] = ts;
            tlens[ntok] = (size_t)(q - ts);
            ntok++;
        }
        if (ntok >= 2) {
            if (tlens[0] == 10 && strncmp(toks[0], "nameserver", 10) == 0) {
                char ipbuf[128];
                size_t copy_len = tlens[1];
                /* Strip IPv6 %zone suffix if present; numeric without zone? */
                const char *pct = memchr(toks[1], '%', copy_len);
                if (pct) {
                    /* Scoped link-local resolver: keep OS fallback or skip. */
                    copy_len = (size_t)(pct - toks[1]);
                }
                if (copy_len > 0 && copy_len < sizeof(ipbuf) && !pct) {
                    memcpy(ipbuf, toks[1], copy_len);
                    ipbuf[copy_len] = '\0';
                    sl_res_ip ip;
                    if (sl_res_parse_ip_str(ipbuf, &ip) &&
                        nparsed < SL_RES_MAX_SERVERS) {
                        parsed_servers[nparsed].ip = ip;
                        parsed_servers[nparsed].port = 53U;
                        nparsed++;
                    }
                }
            } else if (tlens[0] == 6 && strncmp(toks[0], "search", 6) == 0) {
                cfg->nsearch = 0;
                for (int i = 1; i < ntok && cfg->nsearch < SL_RES_MAX_SEARCH;
                     i++) {
                    char tmp[SL_RES_NAME_BUF];
                    if (tlens[i] < sizeof(tmp)) {
                        memcpy(tmp, toks[i], tlens[i]);
                        tmp[tlens[i]] = '\0';
                        if (sl_res_canonical_name(
                                tmp, cfg->search[cfg->nsearch],
                                sizeof(cfg->search[cfg->nsearch])) == 0) {
                            cfg->nsearch++;
                        }
                    }
                }
            } else if (tlens[0] == 6 && strncmp(toks[0], "domain", 6) == 0) {
                char tmp[SL_RES_NAME_BUF];
                if (tlens[1] < sizeof(tmp)) {
                    memcpy(tmp, toks[1], tlens[1]);
                    tmp[tlens[1]] = '\0';
                    cfg->nsearch = 0;
                    if (sl_res_canonical_name(tmp, cfg->search[0],
                                              sizeof(cfg->search[0])) == 0) {
                        cfg->nsearch = 1;
                    }
                }
            } else if (tlens[0] == 7 && strncmp(toks[0], "options", 7) == 0) {
                for (int i = 1; i < ntok; i++) {
                    if (tlens[i] > 6 && strncmp(toks[i], "ndots:", 6) == 0) {
                        cfg->ndots = sl_res_parse_uint_range(
                            toks[i] + 6, tlens[i] - 6, 0, 15, cfg->ndots);
                    } else if (tlens[i] > 8 &&
                               strncmp(toks[i], "timeout:", 8) == 0) {
                        int sec = sl_res_parse_uint_range(
                            toks[i] + 8, tlens[i] - 8, 1, 30, 5);
                        cfg->timeout_ms = sec * 1000;
                    } else if (tlens[i] > 9 &&
                               strncmp(toks[i], "attempts:", 9) == 0) {
                        cfg->attempts = sl_res_parse_uint_range(
                            toks[i] + 9, tlens[i] - 9, 1, 5, cfg->attempts);
                    } else if (tlens[i] == 6 &&
                               strncmp(toks[i], "rotate", 6) == 0) {
                        cfg->rotate = 1;
                    }
                }
            }
        }
        if (!nl) break;
        p = nl + 1;
    }

    if (nparsed > 0) {
        cfg->nservers = nparsed;
        cfg->has_resolv_servers = 1;
        for (int i = 0; i < nparsed; i++) cfg->servers[i] = parsed_servers[i];
    }
}

/* Parses comma/space separated server list: `ip`, `ip:port`, `[ip6]`, `[ip6]:port`. */
static int sl_res_parse_server_list(const char *spec, sl_res_cfg *cfg) {
    if (!spec || !cfg || spec[0] == '\0') return -1;
    sl_res_server out[SL_RES_MAX_SERVERS];
    int nout = 0;

    const char *p = spec;
    while (*p && nout < SL_RES_MAX_SERVERS) {
        while (*p && (sl_res_is_space((unsigned char)*p) || *p == ',')) p++;
        if (!*p) break;
        const char *ts = p;
        while (*p && !sl_res_is_space((unsigned char)*p) && *p != ',') p++;
        size_t tlen = (size_t)(p - ts);
        if (tlen == 0 || tlen >= 128) continue;

        char hostbuf[128];
        uint16_t port = 53U;
        if (ts[0] == '[') {
            const char *rb = memchr(ts + 1, ']', tlen - 1);
            if (!rb) continue;
            size_t hlen = (size_t)(rb - (ts + 1));
            if (hlen == 0 || hlen >= sizeof(hostbuf)) continue;
            memcpy(hostbuf, ts + 1, hlen);
            hostbuf[hlen] = '\0';
            if ((size_t)(rb + 1 - ts) < tlen) {
                if (rb[1] != ':') continue;
                int pval = sl_res_parse_uint_range(
                    rb + 2, tlen - (size_t)(rb + 2 - ts), 1, 65535, -1);
                if (pval <= 0) continue;
                port = (uint16_t)pval;
            }
        } else {
            const char *first_colon = memchr(ts, ':', tlen);
            const char *last_colon = NULL;
            for (size_t i = 0; i < tlen; i++) {
                if (ts[i] == ':') last_colon = ts + i;
            }
            if (first_colon && first_colon == last_colon) {
                /* IPv4:port */
                size_t hlen = (size_t)(first_colon - ts);
                if (hlen == 0 || hlen >= sizeof(hostbuf)) continue;
                memcpy(hostbuf, ts, hlen);
                hostbuf[hlen] = '\0';
                int pval = sl_res_parse_uint_range(
                    first_colon + 1, tlen - hlen - 1, 1, 65535, -1);
                if (pval <= 0) continue;
                port = (uint16_t)pval;
            } else {
                memcpy(hostbuf, ts, tlen);
                hostbuf[tlen] = '\0';
            }
        }

        sl_res_ip ip;
        if (sl_res_parse_ip_str(hostbuf, &ip)) {
            out[nout].ip = ip;
            out[nout].port = port;
            nout++;
        }
    }
    if (nout == 0) return -1;
    cfg->nservers = nout;
    cfg->has_resolv_servers = 1;
    for (int i = 0; i < nout; i++) cfg->servers[i] = out[i];
    return 0;
}

/* Returns 1 if nsswitch.conf uses an unhandled backend for `hosts:` before dns. */
static int sl_res_parse_nsswitch(const char *text) {
    if (!text) return 0;
    const char *p = text;
    while (*p) {
        const char *nl = strchr(p, '\n');
        size_t line_len = nl ? (size_t)(nl - p) : strlen(p);
        const char *end = p + line_len;
        for (const char *c = p; c < end; c++) {
            if (*c == '#') {
                end = c;
                break;
            }
        }
        const char *q = p;
        while (q < end && sl_res_is_space((unsigned char)*q)) q++;
        if ((size_t)(end - q) >= 6 && strncmp(q, "hosts:", 6) == 0) {
            q += 6;
            while (q < end) {
                while (q < end && sl_res_is_space((unsigned char)*q)) q++;
                if (q >= end) break;
                if (*q == '[') {
                    const char *rb = memchr(q, ']', (size_t)(end - q));
                    if (!rb) return 1;
                    q = rb + 1;
                    continue;
                }
                const char *ts = q;
                while (q < end && !sl_res_is_space((unsigned char)*q) &&
                       *q != '[') {
                    q++;
                }
                size_t tlen = (size_t)(q - ts);
                int known =
                    (tlen == 5 && strncmp(ts, "files", 5) == 0) ||
                    (tlen == 3 && strncmp(ts, "dns", 3) == 0) ||
                    (tlen == 7 && strncmp(ts, "resolve", 7) == 0) ||
                    (tlen == 10 && strncmp(ts, "myhostname", 10) == 0) ||
                    (tlen == 10 && strncmp(ts, "mymachines", 10) == 0) ||
                    (tlen == 12 && strncmp(ts, "mdns_minimal", 12) == 0) ||
                    (tlen == 13 && strncmp(ts, "mdns4_minimal", 13) == 0) ||
                    (tlen == 13 && strncmp(ts, "mdns6_minimal", 13) == 0);
                if (!known) return 1;
            }
            return 0;
        }
        if (!nl) break;
        p = nl + 1;
    }
    return 0;
}

static void sl_res_hosts_free(sl_res_hosts *h) {
    if (!h) return;
    free(h->entries);
    h->entries = NULL;
    h->len = 0;
    h->cap = 0;
}

static void sl_res_hosts_add(sl_res_hosts *h, const char *canon_name,
                             const sl_res_ip *ip) {
    size_t alen = ip->family == AF_INET ? 4U : 16U;
    for (size_t i = 0; i < h->len; i++) {
        if (strcmp(h->entries[i].name, canon_name) == 0) {
            sl_res_host_entry *e = &h->entries[i];
            for (int j = 0; j < e->nips; j++) {
                if (e->ips[j].family == ip->family &&
                    memcmp(e->ips[j].addr, ip->addr, alen) == 0) {
                    return;
                }
            }
            if (e->nips < SL_RES_MAX_ADDRS) e->ips[e->nips++] = *ip;
            return;
        }
    }
    if (h->len == h->cap) {
        size_t newcap = h->cap ? h->cap * 2 : 32;
        sl_res_host_entry *ne = (sl_res_host_entry *)realloc(
            h->entries, newcap * sizeof(sl_res_host_entry));
        if (!ne) return;
        h->entries = ne;
        h->cap = newcap;
    }
    sl_res_host_entry *e = &h->entries[h->len++];
    memset(e, 0, sizeof(*e));
    memcpy(e->name, canon_name, strlen(canon_name) + 1);
    e->ips[0] = *ip;
    e->nips = 1;
}

static void sl_res_parse_hosts(const char *text, sl_res_hosts *h) {
    memset(h, 0, sizeof(*h));
    if (!text) return;
    const char *p = text;
    while (*p) {
        const char *nl = strchr(p, '\n');
        size_t line_len = nl ? (size_t)(nl - p) : strlen(p);
        const char *end = p + line_len;
        for (const char *c = p; c < end; c++) {
            if (*c == '#') {
                end = c;
                break;
            }
        }
        const char *q = p;
        const char *toks[32];
        size_t tlens[32];
        int ntok = 0;
        while (q < end && ntok < 32) {
            while (q < end && sl_res_is_space((unsigned char)*q)) q++;
            if (q >= end) break;
            const char *ts = q;
            while (q < end && !sl_res_is_space((unsigned char)*q)) q++;
            toks[ntok] = ts;
            tlens[ntok] = (size_t)(q - ts);
            ntok++;
        }
        if (ntok >= 2 && tlens[0] < 128) {
            char ipbuf[128];
            memcpy(ipbuf, toks[0], tlens[0]);
            ipbuf[tlens[0]] = '\0';
            /* Ignore scoped %zone literals in /etc/hosts just as dns.sl does. */
            if (!memchr(ipbuf, '%', tlens[0])) {
                sl_res_ip ip;
                if (sl_res_parse_ip_str(ipbuf, &ip)) {
                    for (int i = 1; i < ntok; i++) {
                        char rawname[SL_RES_NAME_BUF];
                        char canon[SL_RES_NAME_BUF];
                        if (tlens[i] < sizeof(rawname)) {
                            memcpy(rawname, toks[i], tlens[i]);
                            rawname[tlens[i]] = '\0';
                            if (sl_res_canonical_name(rawname, canon,
                                                      sizeof(canon)) == 0) {
                                sl_res_hosts_add(h, canon, &ip);
                            }
                        }
                    }
                }
            }
        }
        if (!nl) break;
        p = nl + 1;
    }
}

static int sl_res_hosts_lookup(const sl_res_hosts *h, const char *canon_name,
                               sl_res_ip *out, int cap) {
    if (!h || !canon_name || !out || cap <= 0) return 0;
    for (size_t i = 0; i < h->len; i++) {
        if (strcmp(h->entries[i].name, canon_name) == 0) {
            int n = h->entries[i].nips < cap ? h->entries[i].nips : cap;
            for (int j = 0; j < n; j++) out[j] = h->entries[i].ips[j];
            return n;
        }
    }
    return 0;
}

static int sl_res_build_candidates(const sl_res_cfg *cfg, const char *raw_name,
                                   char out[SL_RES_MAX_SEARCH + 2]
                                           [SL_RES_NAME_BUF]) {
    if (!cfg || !raw_name || !out) return 0;
    size_t rlen = strlen(raw_name);
    if (rlen == 0) return 0;
    int has_trailing_dot = raw_name[rlen - 1] == '.';
    char base[SL_RES_NAME_BUF];
    if (sl_res_canonical_name(raw_name, base, sizeof(base)) != 0) return 0;

    int count = 0;
    if (has_trailing_dot) {
        memcpy(out[count++], base, strlen(base) + 1);
        return count;
    }

    int dots = 0;
    for (const char *p = base; *p; p++) {
        if (*p == '.') dots++;
    }
    if (dots >= cfg->ndots) memcpy(out[count++], base, strlen(base) + 1);

    size_t blen = strlen(base);
    for (int i = 0; i < cfg->nsearch && count < SL_RES_MAX_SEARCH + 2; i++) {
        size_t slen = strlen(cfg->search[i]);
        if (slen == 0 || blen + 1 + slen > SL_RES_MAX_NAME) continue;
        memcpy(out[count], base, blen);
        out[count][blen] = '.';
        memcpy(out[count] + blen + 1, cfg->search[i], slen + 1);
        count++;
    }
    if (dots < cfg->ndots && count < SL_RES_MAX_SEARCH + 2) {
        memcpy(out[count++], base, blen + 1);
    }
    return count;
}

/* RFC 8305 §4 alternating family interleave with deduplication. */
static int sl_res_interleave(const sl_res_ip *v6, int n6, const sl_res_ip *v4,
                             int n4, int prefer_v6, sl_res_ip *out, int cap) {
    if (!out || cap <= 0) return 0;
    const sl_res_ip *a = prefer_v6 ? v6 : v4;
    int na = prefer_v6 ? n6 : n4;
    const sl_res_ip *b = prefer_v6 ? v4 : v6;
    int nb = prefer_v6 ? n4 : n6;

    int ia = 0, ib = 0, n = 0;
    while ((ia < na || ib < nb) && n < cap) {
        if (ia < na) {
            const sl_res_ip *cand = &a[ia++];
            size_t alen = cand->family == AF_INET ? 4U : 16U;
            int dup = 0;
            for (int k = 0; k < n; k++) {
                if (out[k].family == cand->family &&
                    memcmp(out[k].addr, cand->addr, alen) == 0) {
                    dup = 1;
                    break;
                }
            }
            if (!dup) out[n++] = *cand;
        }
        if (ib < nb && n < cap) {
            const sl_res_ip *cand = &b[ib++];
            size_t alen = cand->family == AF_INET ? 4U : 16U;
            int dup = 0;
            for (int k = 0; k < n; k++) {
                if (out[k].family == cand->family &&
                    memcmp(out[k].addr, cand->addr, alen) == 0) {
                    dup = 1;
                    break;
                }
            }
            if (!dup) out[n++] = *cand;
        }
    }
    return n;
}

static size_t sl_res_cache_hash(const char *name, uint16_t qtype) {
    size_t h = (size_t)qtype * 1099511628211ULL ^ 14695981039346656037ULL;
    for (const unsigned char *p = (const unsigned char *)name; *p; p++) {
        h ^= (size_t)*p;
        h *= 1099511628211ULL;
    }
    return h;
}

static int sl_res_cache_init(sl_res_cache *c, size_t cap) {
    memset(c, 0, sizeof(*c));
    pthread_mutex_init(&c->mu, NULL);
    c->cap = cap ? cap : SL_RES_CACHE_CAP;
    c->slots = (sl_res_cache_entry *)calloc(c->cap, sizeof(sl_res_cache_entry));
    return c->slots ? 0 : -1;
}

static void sl_res_cache_free(sl_res_cache *c) {
    if (!c) return;
    free(c->slots);
    c->slots = NULL;
    c->cap = 0;
    c->count = 0;
    pthread_mutex_destroy(&c->mu);
}

static void sl_res_cache_clear(sl_res_cache *c) {
    if (!c) return;
    pthread_mutex_lock(&c->mu);
    if (c->slots && c->cap > 0) {
        memset(c->slots, 0, c->cap * sizeof(sl_res_cache_entry));
    }
    c->count = 0;
    pthread_mutex_unlock(&c->mu);
}

static int sl_res_cache_get(sl_res_cache *c, const char *canon_name,
                            uint16_t qtype, long long now_ns,
                            sl_res_reply *out, int *is_neg) {
    if (!c || !canon_name || !out) return 0;
    if (is_neg) *is_neg = 0;
    pthread_mutex_lock(&c->mu);
    if (!c->slots || c->cap == 0) {
        pthread_mutex_unlock(&c->mu);
        return 0;
    }
    size_t mask = c->cap - 1U;
    size_t idx = sl_res_cache_hash(canon_name, qtype) & mask;
    int hit = 0;
    for (size_t step = 0; step < c->cap; step++) {
        sl_res_cache_entry *e = &c->slots[(idx + step) & mask];
        if (!e->used) break;
        if (e->used == 1 && e->qtype == qtype &&
            strcmp(e->name, canon_name) == 0) {
            if (e->expires_ns <= now_ns) {
                e->used = 2; /* tombstone */
                if (c->count > 0) c->count--;
                break;
            }
            memset(out, 0, sizeof(*out));
            out->rcode = e->rcode;
            out->nips = e->nips;
            for (int i = 0; i < e->nips; i++) out->ips[i] = e->ips[i];
            out->has_cname = e->has_cname;
            if (e->has_cname)
                memcpy(out->cname, e->cname, strlen(e->cname) + 1);
            if (is_neg) *is_neg = (e->nips == 0 && !e->has_cname);
            hit = 1;
            break;
        }
    }
    pthread_mutex_unlock(&c->mu);
    return hit;
}

static void sl_res_cache_put(sl_res_cache *c, const char *canon_name,
                             uint16_t qtype, long long now_ns,
                             const sl_res_reply *rep) {
    if (!c || !canon_name || !rep) return;
    if (rep->rcode != SL_RES_RCODE_NOERROR &&
        rep->rcode != SL_RES_RCODE_NXDOMAIN) {
        return;
    }

    uint32_t ttl = 0U;
    if (rep->nips > 0 || rep->has_cname) {
        if (!rep->has_ttl) return;
        ttl = rep->min_ttl;
    } else {
        if (!rep->has_soa) return;
        ttl = rep->soa_neg_ttl;
    }
    if (ttl == 0U) return;
    if (ttl > SL_RES_MAX_TTL) ttl = SL_RES_MAX_TTL;
    long long expires = now_ns + (long long)ttl * 1000000000LL;

    pthread_mutex_lock(&c->mu);
    if (!c->slots || c->cap == 0) {
        pthread_mutex_unlock(&c->mu);
        return;
    }
    /* Sweep expired entries when table gets half full. */
    if ((c->count + 1U) * 2U >= c->cap) {
        size_t live = 0;
        for (size_t i = 0; i < c->cap; i++) {
            if (c->slots[i].used == 1) {
                if (c->slots[i].expires_ns <= now_ns) {
                    c->slots[i].used = 2;
                } else {
                    live++;
                }
            }
        }
        c->count = live;
        if ((c->count + 1U) * 2U >= c->cap) {
            memset(c->slots, 0, c->cap * sizeof(sl_res_cache_entry));
            c->count = 0;
        }
    }

    size_t mask = c->cap - 1U;
    size_t idx = sl_res_cache_hash(canon_name, qtype) & mask;
    size_t first_avail = (size_t)-1;
    sl_res_cache_entry *target = NULL;
    for (size_t step = 0; step < c->cap; step++) {
        size_t pos = (idx + step) & mask;
        sl_res_cache_entry *e = &c->slots[pos];
        if (e->used == 0) {
            target = first_avail != (size_t)-1 ? &c->slots[first_avail] : e;
            break;
        }
        if (e->used == 2) {
            if (first_avail == (size_t)-1) first_avail = pos;
            continue;
        }
        if (e->qtype == qtype && strcmp(e->name, canon_name) == 0) {
            target = e;
            break;
        }
    }
    if (!target && first_avail != (size_t)-1) {
        target = &c->slots[first_avail];
    }
    if (target) {
        if (target->used != 1) c->count++;
        memset(target, 0, sizeof(*target));
        target->used = 1;
        memcpy(target->name, canon_name, strlen(canon_name) + 1);
        target->qtype = qtype;
        target->rcode = rep->rcode;
        target->nips = rep->nips;
        for (int i = 0; i < rep->nips; i++) target->ips[i] = rep->ips[i];
        target->has_cname = rep->has_cname;
        if (rep->has_cname)
            memcpy(target->cname, rep->cname, strlen(rep->cname) + 1);
        target->expires_ns = expires;
    }
    pthread_mutex_unlock(&c->mu);
}

/* The error a dial gives when every address failed: the last, unless one
 * failed for want of something on this machine (a free port, a file
 * descriptor). localhost is two addresses, and most servers listen on one:
 * with no port left for that one, the dial said "Connection refused", for
 * the other. */
static int sl_he_err(int had, int now) {
    switch (had) {
    case EADDRNOTAVAIL: case EMFILE: case ENFILE: case ENOBUFS: case ENOMEM:
        return had;
    }
    return now;
}
