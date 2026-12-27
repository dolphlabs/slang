#include "../../runtime/sl_resolver.c"

#include <assert.h>
#include <stdio.h>

static void put_be16(uint8_t *p, uint16_t v) {
    p[0] = (uint8_t)(v >> 8);
    p[1] = (uint8_t)(v & 0xffU);
}

static void put_be32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v >> 24);
    p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8);
    p[3] = (uint8_t)(v & 0xffU);
}

static size_t emit_name(uint8_t *p, const char *name) {
    size_t n = 0;
    const char *s = name;
    while (*s) {
        const char *dot = strchr(s, '.');
        size_t len = dot ? (size_t)(dot - s) : strlen(s);
        p[n++] = (uint8_t)len;
        memcpy(p + n, s, len);
        n += len;
        if (!dot) break;
        s = dot + 1;
    }
    p[n++] = 0;
    return n;
}

static void test_names_and_wire(void) {
    char out[256];
    assert(sl_res_canonical_name("API.Example.COM.", out, sizeof(out)) == 0);
    assert(strcmp(out, "api.example.com") == 0);
    assert(sl_res_canonical_name("", out, sizeof(out)) == -1);
    assert(sl_res_canonical_name("bad..host", out, sizeof(out)) == -1);
    assert(sl_res_canonical_name("has space.com", out, sizeof(out)) == -1);

    uint8_t q[512];
    int qlen = sl_res_encode_query(0x4242U, "api.example.com", SL_RES_QTYPE_AAAA,
                                   q, sizeof(q));
    assert(qlen > 27);
    assert(sl_res_get16(q) == 0x4242U);
    assert(sl_res_get16(q + 4) == 1U);  /* QDCOUNT */
    assert(sl_res_get16(q + 10) == 1U); /* ARCOUNT OPT */

    /* Self-referencing compression pointer must fail cleanly. */
    uint8_t loop_pkt[32];
    memset(loop_pkt, 0, sizeof(loop_pkt));
    put_be16(loop_pkt, 1);
    put_be16(loop_pkt + 2, 0x8180);
    put_be16(loop_pkt + 4, 1);
    loop_pkt[12] = 0xc0;
    loop_pkt[13] = 0x0c; /* points to itself */
    put_be16(loop_pkt + 14, SL_RES_QTYPE_A);
    put_be16(loop_pkt + 16, 1);
    sl_res_reply rep;
    assert(sl_res_decode_reply(loop_pkt, 18, 1, "a.example", SL_RES_QTYPE_A,
                               &rep) == -1);

    /* Forward pointer must fail cleanly. */
    loop_pkt[13] = 0x10;
    assert(sl_res_decode_reply(loop_pkt, 18, 1, "a.example", SL_RES_QTYPE_A,
                               &rep) == -1);

    /* Valid A response with in-packet CNAME chain in reverse order + RFC 2181 TTL. */
    uint8_t pkt[512];
    memset(pkt, 0, sizeof(pkt));
    put_be16(pkt, 0x1234U);
    put_be16(pkt + 2, 0x8180U);
    put_be16(pkt + 4, 1U);
    put_be16(pkt + 6, 2U); /* 2 answers */
    size_t p = 12;
    p += emit_name(pkt + p, "edge.example.com");
    put_be16(pkt + p, SL_RES_QTYPE_A);
    put_be16(pkt + p + 2, 1U);
    p += 4;

    /* Put A record for target FIRST so order independence is exercised. */
    p += emit_name(pkt + p, "cdn.example.com");
    put_be16(pkt + p, SL_RES_QTYPE_A);
    put_be16(pkt + p + 2, 1U);
    put_be32(pkt + p + 4, 45U);
    put_be16(pkt + p + 8, 4U);
    pkt[p + 10] = 192;
    pkt[p + 11] = 0;
    pkt[p + 12] = 2;
    pkt[p + 13] = 77;
    p += 14;

    /* Then CNAME from edge.example.com -> cdn.example.com. */
    pkt[p++] = 0xc0;
    pkt[p++] = 0x0c;
    put_be16(pkt + p, SL_RES_QTYPE_CNAME);
    put_be16(pkt + p + 2, 1U);
    put_be32(pkt + p + 4, 120U);
    uint8_t cname_wire[64];
    size_t clen = emit_name(cname_wire, "cdn.example.com");
    put_be16(pkt + p + 8, (uint16_t)clen);
    memcpy(pkt + p + 10, cname_wire, clen);
    p += 10 + clen;

    /* Wrong ID rejected. */
    assert(sl_res_decode_reply(pkt, p, 0x9999U, "edge.example.com",
                               SL_RES_QTYPE_A, &rep) == -1);
    assert(sl_res_decode_reply(pkt, p, 0x1234U, "edge.example.com",
                               SL_RES_QTYPE_A, &rep) == 0);
    assert(rep.rcode == SL_RES_RCODE_NOERROR);
    assert(rep.nips == 1);
    assert(rep.ips[0].family == AF_INET);
    assert(rep.ips[0].addr[0] == 192 && rep.ips[0].addr[3] == 77);
    assert(rep.has_ttl && rep.min_ttl == 45U);

    /* NXDOMAIN with SOA negative TTL. */
    memset(pkt, 0, sizeof(pkt));
    put_be16(pkt, 0x7777U);
    put_be16(pkt + 2, 0x8183U); /* RCODE=NXDOMAIN (3) */
    put_be16(pkt + 4, 1U);
    put_be16(pkt + 8, 1U); /* NSCOUNT=1 */
    p = 12;
    p += emit_name(pkt + p, "missing.example.com");
    put_be16(pkt + p, SL_RES_QTYPE_AAAA);
    put_be16(pkt + p + 2, 1U);
    p += 4;
    p += emit_name(pkt + p, "example.com");
    put_be16(pkt + p, SL_RES_QTYPE_SOA);
    put_be16(pkt + p + 2, 1U);
    put_be32(pkt + p + 4, 300U); /* RR TTL */
    size_t rdlen_at = p + 8;
    p += 10;
    size_t rdata_start = p;
    p += emit_name(pkt + p, "ns1.example.com");
    p += emit_name(pkt + p, "hostmaster.example.com");
    put_be32(pkt + p, 1U);
    put_be32(pkt + p + 4, 3600U);
    put_be32(pkt + p + 8, 600U);
    put_be32(pkt + p + 12, 86400U);
    put_be32(pkt + p + 16, 42U); /* MINIMUM = 42 < 300 */
    p += 20;
    put_be16(pkt + rdlen_at, (uint16_t)(p - rdata_start));

    assert(sl_res_decode_reply(pkt, p, 0x7777U, "missing.example.com",
                               SL_RES_QTYPE_AAAA, &rep) == 0);
    assert(rep.rcode == SL_RES_RCODE_NXDOMAIN);
    assert(rep.nips == 0);
    assert(rep.has_soa && rep.soa_neg_ttl == 42U);
}

static void test_configs_and_interleave(void) {
    sl_res_cfg cfg;
    sl_res_parse_resolv_conf(
        "# comment\n"
        "nameserver 1.1.1.1\n"
        "nameserver 2606:4700:4700::1111\n"
        "search corp.example.com dev.example.com\n"
        "options ndots:2 timeout:3 attempts:4 rotate\n",
        &cfg);
    assert(cfg.has_resolv_servers == 1);
    assert(cfg.nservers == 2);
    assert(cfg.servers[0].ip.family == AF_INET);
    assert(cfg.servers[1].ip.family == AF_INET6);
    assert(cfg.nsearch == 2);
    assert(strcmp(cfg.search[0], "corp.example.com") == 0);
    assert(cfg.ndots == 2 && cfg.timeout_ms == 3000 && cfg.attempts == 4 &&
           cfg.rotate == 1);

    char cands[SL_RES_MAX_SEARCH + 2][SL_RES_NAME_BUF];
    int nc = sl_res_build_candidates(&cfg, "db", cands);
    /* dots=0 < ndots=2 -> search domains first, then bare name */
    assert(nc == 3);
    assert(strcmp(cands[0], "db.corp.example.com") == 0);
    assert(strcmp(cands[1], "db.dev.example.com") == 0);
    assert(strcmp(cands[2], "db") == 0);

    nc = sl_res_build_candidates(&cfg, "db.prod.example.com", cands);
    /* dots=3 >= ndots=2 -> bare name first */
    assert(nc == 3);
    assert(strcmp(cands[0], "db.prod.example.com") == 0);

    assert(sl_res_parse_server_list("127.0.0.1:5353,[::1]:5454", &cfg) == 0);
    assert(cfg.nservers == 2);
    assert(cfg.servers[0].port == 5353);
    assert(cfg.servers[1].ip.family == AF_INET6 && cfg.servers[1].port == 5454);

    assert(sl_res_parse_nsswitch(
               "passwd: files\nhosts: files mdns4_minimal [NOTFOUND=return] dns myhostname\n") ==
           0);
    assert(sl_res_parse_nsswitch("hosts: files ldap dns\n") == 1);

    sl_res_hosts hosts;
    sl_res_parse_hosts(
        "127.0.0.1 localhost web.internal\n"
        "::1 web.internal\n"
        "bad-ip ignored.internal\n",
        &hosts);
    sl_res_ip hips[4];
    int nh = sl_res_hosts_lookup(&hosts, "web.internal", hips, 4);
    assert(nh == 2);
    assert(hips[0].family == AF_INET && hips[1].family == AF_INET6);
    assert(sl_res_hosts_lookup(&hosts, "ignored.internal", hips, 4) == 0);
    sl_res_hosts_free(&hosts);

    sl_res_ip v6[2], v4[2], mixed[4];
    assert(sl_res_parse_ip_str("2001:db8::1", &v6[0]));
    assert(sl_res_parse_ip_str("2001:db8::2", &v6[1]));
    assert(sl_res_parse_ip_str("192.0.2.1", &v4[0]));
    assert(sl_res_parse_ip_str("192.0.2.2", &v4[1]));
    int nm = sl_res_interleave(v6, 2, v4, 2, 1, mixed, 4);
    assert(nm == 4);
    assert(mixed[0].family == AF_INET6 && mixed[1].family == AF_INET);
    assert(mixed[2].family == AF_INET6 && mixed[3].family == AF_INET);
}

static void test_cache(void) {
    sl_res_cache c;
    assert(sl_res_cache_init(&c, 64) == 0);

    sl_res_reply rep;
    memset(&rep, 0, sizeof(rep));
    rep.rcode = SL_RES_RCODE_NOERROR;
    rep.has_ttl = 1;
    rep.min_ttl = 10;
    assert(sl_res_parse_ip_str("192.0.2.5", &rep.ips[0]));
    rep.nips = 1;

    long long t0 = 1000000000000LL;
    sl_res_cache_put(&c, "api.example.com", SL_RES_QTYPE_A, t0, &rep);

    sl_res_reply got;
    int is_neg = 0;
    assert(sl_res_cache_get(&c, "api.example.com", SL_RES_QTYPE_A,
                            t0 + 5000000000LL, &got, &is_neg) == 1);
    assert(is_neg == 0 && got.nips == 1 && got.ips[0].addr[3] == 5);
    /* Expired after 10s */
    assert(sl_res_cache_get(&c, "api.example.com", SL_RES_QTYPE_A,
                            t0 + 11000000000LL, &got, &is_neg) == 0);

    /* Negative SOA cache */
    sl_res_reply nx;
    memset(&nx, 0, sizeof(nx));
    nx.rcode = SL_RES_RCODE_NXDOMAIN;
    nx.has_soa = 1;
    nx.soa_neg_ttl = 30;
    sl_res_cache_put(&c, "nope.example.com", SL_RES_QTYPE_AAAA, t0, &nx);
    assert(sl_res_cache_get(&c, "nope.example.com", SL_RES_QTYPE_AAAA,
                            t0 + 1000000000LL, &got, &is_neg) == 1);
    assert(is_neg == 1 && got.rcode == SL_RES_RCODE_NXDOMAIN);

    assert(sl_res_rand16() != 0 || sl_res_rand16() != 0);
    sl_res_cache_free(&c);
}

/* A dial that could not try the address that would have worked says so. */
static void test_dial_error(void) {
    assert(sl_he_err(ECONNREFUSED, EADDRNOTAVAIL) == EADDRNOTAVAIL);
    assert(sl_he_err(EADDRNOTAVAIL, ECONNREFUSED) == EADDRNOTAVAIL);
    assert(sl_he_err(EMFILE, ECONNREFUSED) == EMFILE);
    assert(sl_he_err(ENETUNREACH, ECONNREFUSED) == ECONNREFUSED);
}

int main(void) {
    test_names_and_wire();
    test_dial_error();
    test_configs_and_interleave();
    test_cache();
    printf("resolver unit tests ok\n");
    return 0;
}
