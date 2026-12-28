#ifndef SL_TLS_H
#include "sl_tls.h"
#endif

#include <arpa/inet.h>
#include <openssl/bio.h>
#include <openssl/err.h>
#include <openssl/ocsp.h>
#include <openssl/pem.h>
#include <openssl/rand.h>
#include <openssl/ssl.h>
#include <strings.h>

/* ---- net: TLS listener/dialer built on OpenSSL ---- */

static sl_res_rawptr_str *sl_net_ok_rawptr(void *v) {
    sl_res_rawptr_str *r = (sl_res_rawptr_str *)sl_alloc(sizeof(sl_res_rawptr_str));
    r->ok = true;
    r->v = v;
    return r;
}

static sl_res_rawptr_str *sl_net_err_rawptr(const char *msg) {
    sl_res_rawptr_str *r = (sl_res_rawptr_str *)sl_alloc(sizeof(sl_res_rawptr_str));
    r->ok = false;
    r->e = sl_strdup(msg);
    return r;
}

/* sl_net_err_rawptr for a message this file made (sl_tls_last_error,
 * sl_tls_check_client, sl_strdup): the result keeps its own copy, so the
 * message is released. Passing one to sl_net_err_rawptr leaked it on every
 * failed handshake. */
static sl_res_rawptr_str *sl_net_err_rawptr_take(char *msg) {
    sl_res_rawptr_str *r = sl_net_err_rawptr(msg);
    sl_release_str(msg);
    return r;
}

/* The snprintf branch is bracketed for libc's locale-internal
 * locking (see sl_str_from_int, sl_containers.c). ERR_error_string_n itself not separately
 * addressed here: OpenSSL 1.1.0+'s error queue is thread-local, not
 * behind a shared lock, so it doesn't share the same crash-class
 * risk -- an async-preempted task migrating mid-call could still, in
 * principle, read a DIFFERENT thread's error state on resume (a
 * correctness nuance, not the crash-class bug this slice's other
 * brackets close), not chased further here. */
static char *sl_tls_last_error(void) {
    unsigned long e = ERR_get_error();
    char buf[256];
    if (e == 0) {
        sl_rt_preempt_disable();
        snprintf(buf, sizeof(buf), "unknown TLS error");
        sl_rt_preempt_enable();
    } else {
        ERR_error_string_n(e, buf, sizeof(buf));
    }
    return sl_strdup(buf);
}

typedef struct { unsigned char *wire; unsigned int len; } sl_alpn_list;

#define SL_TLS_CLIENT_SESS_CAP 256

typedef struct sl_tls_client_sess {
    char *host;
    SSL_SESSION *sess;
    struct sl_tls_client_sess *next;
} sl_tls_client_sess;

typedef struct sl_sni_cert {
    char *host;
    SSL_CTX *ctx;
    struct sl_sni_cert *next;
} sl_sni_cert;

/* Per-SSL_CTX hardened state: protects zero-downtime cert/SNI hot-reload,
 * OCSP stapling response bytes, protocol/cipher policy propagation to SNI
 * leaf contexts, and the client-side session cache. */
typedef struct sl_tls_ctx_state {
    pthread_mutex_t mu;
    int is_server;
    int mtls;
    int min_proto;
    int max_proto;
    char *tls12_ciphers;
    char *tls13_ciphers;
    int client_sess_cache;
    int client_sess_count;
    sl_tls_client_sess *client_sessions;
    int client_request_ocsp;
    unsigned char *ocsp_der;
    size_t ocsp_len;
    sl_alpn_list *alpn;
    sl_sni_cert *sni;
} sl_tls_ctx_state;

static int sl_tls_ctx_ex = -1;
static pthread_once_t sl_tls_ctx_once = PTHREAD_ONCE_INIT;

static void sl_tls_ctx_state_free_cb(void *parent, void *ptr,
                                     CRYPTO_EX_DATA *ad, int idx, long argl,
                                     void *argp) {
    (void)parent; (void)ad; (void)idx; (void)argl; (void)argp;
    if (!ptr) return;
    sl_tls_ctx_state *st = (sl_tls_ctx_state *)ptr;
    free(st->tls12_ciphers);
    free(st->tls13_ciphers);
    free(st->ocsp_der);
    if (st->alpn) {
        free(st->alpn->wire);
        free(st->alpn);
    }
    sl_tls_client_sess *cs = st->client_sessions;
    while (cs) {
        sl_tls_client_sess *nxt = cs->next;
        free(cs->host);
        SSL_SESSION_free(cs->sess);
        free(cs);
        cs = nxt;
    }
    sl_sni_cert *sc = st->sni;
    while (sc) {
        sl_sni_cert *nxt = sc->next;
        free(sc->host);
        SSL_CTX_free(sc->ctx);
        free(sc);
        sc = nxt;
    }
    pthread_mutex_destroy(&st->mu);
    free(st);
}

static void sl_tls_ctx_init_index(void) {
    sl_tls_ctx_ex = SSL_CTX_get_ex_new_index(0, NULL, NULL, NULL,
                                             sl_tls_ctx_state_free_cb);
}

/* Caller holds preempt_disable. */
static sl_tls_ctx_state *sl_tls_ctx_get_state(SSL_CTX *ctx) {
    if (!ctx) return NULL;
    pthread_once(&sl_tls_ctx_once, sl_tls_ctx_init_index);
    if (sl_tls_ctx_ex < 0) return NULL;
    sl_tls_ctx_state *st = (sl_tls_ctx_state *)SSL_CTX_get_ex_data(ctx, sl_tls_ctx_ex);
    if (st) return st;
    st = (sl_tls_ctx_state *)calloc(1, sizeof(sl_tls_ctx_state));
    if (!st) return NULL;
    pthread_mutex_init(&st->mu, NULL);
    if (SSL_CTX_set_ex_data(ctx, sl_tls_ctx_ex, st) != 1) {
        pthread_mutex_destroy(&st->mu);
        free(st);
        return NULL;
    }
    return st;
}

static int sl_tls_new_session_cb(SSL *ssl, SSL_SESSION *sess) {
    SSL_CTX *ctx = SSL_get_SSL_CTX(ssl);
    sl_tls_ctx_state *st = sl_tls_ctx_get_state(ctx);
    if (!st || !st->client_sess_cache) return 0;
    const char *host = SSL_get_servername(ssl, TLSEXT_NAMETYPE_host_name);
    if (!host || !host[0]) return 0;

    pthread_mutex_lock(&st->mu);
    sl_tls_client_sess *cur = st->client_sessions;
    for (; cur; cur = cur->next) {
        if (strcasecmp(cur->host, host) == 0) {
            SSL_SESSION_free(cur->sess);
            cur->sess = sess;
            pthread_mutex_unlock(&st->mu);
            return 1; /* we own sess */
        }
    }
    /* Evict tail if at capacity. */
    if (st->client_sess_count >= SL_TLS_CLIENT_SESS_CAP && st->client_sessions) {
        sl_tls_client_sess **pp = &st->client_sessions;
        while ((*pp)->next) pp = &(*pp)->next;
        sl_tls_client_sess *tail = *pp;
        *pp = NULL;
        free(tail->host);
        SSL_SESSION_free(tail->sess);
        free(tail);
        st->client_sess_count--;
    }
    sl_tls_client_sess *ent = (sl_tls_client_sess *)malloc(sizeof(sl_tls_client_sess));
    if (!ent) {
        pthread_mutex_unlock(&st->mu);
        return 0;
    }
    ent->host = strdup(host);
    if (!ent->host) {
        free(ent);
        pthread_mutex_unlock(&st->mu);
        return 0;
    }
    ent->sess = sess;
    ent->next = st->client_sessions;
    st->client_sessions = ent;
    st->client_sess_count++;
    pthread_mutex_unlock(&st->mu);
    return 1; /* we own sess */
}

static int sl_tls_ocsp_cb(SSL *ssl, void *arg) {
    (void)arg;
    SSL_CTX *ctx = SSL_get_SSL_CTX(ssl);
    sl_tls_ctx_state *st = sl_tls_ctx_get_state(ctx);
    if (!st) return SSL_TLSEXT_ERR_NOACK;
    pthread_mutex_lock(&st->mu);
    if (!st->ocsp_der || st->ocsp_len == 0) {
        pthread_mutex_unlock(&st->mu);
        return SSL_TLSEXT_ERR_NOACK;
    }
    unsigned char *copy = (unsigned char *)OPENSSL_malloc(st->ocsp_len);
    size_t len = st->ocsp_len;
    if (copy) memcpy(copy, st->ocsp_der, len);
    pthread_mutex_unlock(&st->mu);
    if (!copy) return SSL_TLSEXT_ERR_NOACK;
    if (SSL_set_tlsext_status_ocsp_resp(ssl, copy, (long)len) != 1) {
        OPENSSL_free(copy);
        return SSL_TLSEXT_ERR_NOACK;
    }
#ifdef SSL_CTRL_SET_TLSEXT_STATUS_REQ_OCSP_RESP_EX
    {
        const unsigned char *p = copy;
        OCSP_RESPONSE *resp = d2i_OCSP_RESPONSE(NULL, &p, (long)len);
        if (resp) {
            STACK_OF(OCSP_RESPONSE) *sk = sk_OCSP_RESPONSE_new_null();
            if (sk && sk_OCSP_RESPONSE_push(sk, resp) > 0) {
                SSL_set0_tlsext_status_ocsp_resp_ex(ssl, sk);
            } else {
                OCSP_RESPONSE_free(resp);
                sk_OCSP_RESPONSE_free(sk);
            }
        }
    }
#endif
    return SSL_TLSEXT_ERR_OK;
}

static void sl_tls_err_into(char *buf, size_t n);

static int sl_tls_load_pem_into_ctx(SSL_CTX *ctx, const char *chain_pem,
                                    const char *key_pem, char *why, size_t n) {
    if (!chain_pem || !chain_pem[0] || !key_pem || !key_pem[0]) {
        snprintf(why, n, "empty certificate or key PEM");
        return 0;
    }
    BIO *cbio = BIO_new_mem_buf(chain_pem, -1);
    if (!cbio) { sl_tls_err_into(why, n); return 0; }
    X509 *leaf = PEM_read_bio_X509_AUX(cbio, NULL, NULL, NULL);
    if (!leaf) {
        sl_tls_err_into(why, n);
        BIO_free(cbio);
        return 0;
    }
    if (SSL_CTX_use_certificate(ctx, leaf) != 1) {
        sl_tls_err_into(why, n);
        X509_free(leaf);
        BIO_free(cbio);
        return 0;
    }
    X509_free(leaf);
    SSL_CTX_clear_extra_chain_certs(ctx);
    for (;;) {
        X509 *ca = PEM_read_bio_X509(cbio, NULL, NULL, NULL);
        if (!ca) {
            unsigned long e = ERR_peek_last_error();
            if (ERR_GET_LIB(e) == ERR_LIB_PEM &&
                ERR_GET_REASON(e) == PEM_R_NO_START_LINE) {
                ERR_clear_error();
                break;
            }
            sl_tls_err_into(why, n);
            BIO_free(cbio);
            return 0;
        }
        if (SSL_CTX_add_extra_chain_cert(ctx, ca) != 1) {
            sl_tls_err_into(why, n);
            X509_free(ca);
            BIO_free(cbio);
            return 0;
        }
    }
    BIO_free(cbio);

    BIO *kbio = BIO_new_mem_buf(key_pem, -1);
    if (!kbio) { sl_tls_err_into(why, n); return 0; }
    EVP_PKEY *pkey = PEM_read_bio_PrivateKey(kbio, NULL, NULL, NULL);
    BIO_free(kbio);
    if (!pkey) { sl_tls_err_into(why, n); return 0; }
    if (SSL_CTX_use_PrivateKey(ctx, pkey) != 1) {
        sl_tls_err_into(why, n);
        EVP_PKEY_free(pkey);
        return 0;
    }
    EVP_PKEY_free(pkey);
    if (SSL_CTX_check_private_key(ctx) != 1) {
        snprintf(why, n, "certificate/key mismatch");
        return 0;
    }
    return 1;
}

static int sl_tls_mu_ex = -1;
static pthread_once_t sl_tls_mu_once = PTHREAD_ONCE_INIT;

static void sl_tls_mu_free_cb(void *parent, void *ptr, CRYPTO_EX_DATA *ad,
                              int idx, long argl, void *argp) {
    (void)parent; (void)ad; (void)idx; (void)argl; (void)argp;
    if (!ptr) return;
    pthread_mutex_t *mu = (pthread_mutex_t *)ptr;
    pthread_mutex_destroy(mu);
    free(mu);
}

static void sl_tls_mu_init_index(void) {
    sl_tls_mu_ex = SSL_get_ex_new_index(0, NULL, NULL, NULL, sl_tls_mu_free_cb);
}

static void sl_tls_attach_mu(SSL *ssl) {
    sl_rt_preempt_disable();
    pthread_once(&sl_tls_mu_once, sl_tls_mu_init_index);
    if (sl_tls_mu_ex >= 0) {
        pthread_mutex_t *mu = (pthread_mutex_t *)malloc(sizeof(pthread_mutex_t));
        if (mu) {
            pthread_mutex_init(mu, NULL);
            if (SSL_set_ex_data(ssl, sl_tls_mu_ex, mu) != 1) {
                pthread_mutex_destroy(mu);
                free(mu);
            }
        }
    }
    sl_rt_preempt_enable();
}

static pthread_mutex_t *sl_tls_ssl_lock(SSL *ssl) {
    sl_rt_preempt_disable();
    pthread_mutex_t *mu = (sl_tls_mu_ex >= 0)
        ? (pthread_mutex_t *)SSL_get_ex_data(ssl, sl_tls_mu_ex)
        : NULL;
    if (mu) pthread_mutex_lock(mu);
    return mu;
}

static void sl_tls_ssl_unlock(pthread_mutex_t *mu) {
    if (mu) pthread_mutex_unlock(mu);
    sl_rt_preempt_enable();
}

/* OpenSSL's reason for the last failure into buf, with no allocation:
 * for use inside a preempt bracket, copied out with sl_strdup after it. */
static void sl_tls_err_into(char *buf, size_t n) {
    unsigned long e = ERR_get_error();
    if (e == 0)
        snprintf(buf, n, "unknown TLS error");
    else
        ERR_error_string_n(e, buf, n);
}

/* Building a context takes OpenSSL's provider and name-map locks (the
 * first ones on a thread fetch every signature algorithm), so the work
 * runs in a preempt bracket: a preempt signal landing in one of those
 * lock waits on macOS loses the wakeup and hangs every worker (#557's
 * class). Each returns NULL with why filled on failure. */
/* Helper: create SSL from ctx while holding the context's reload mutex so
 * concurrent hot-reloads never race with SSL_new. Caller holds preempt_disable. */
static SSL *sl_tls_ssl_new_locked(SSL_CTX *ctx) {
    sl_tls_ctx_state *st = sl_tls_ctx_get_state(ctx);
    if (st) pthread_mutex_lock(&st->mu);
    SSL *ssl = SSL_new(ctx);
    if (st) pthread_mutex_unlock(&st->mu);
    return ssl;
}

static SSL_CTX *sl_tls_server_ctx_raw(const char *cert_path, const char *key_path,
                                      char *why, size_t n) {
    SSL_CTX *ctx = SSL_CTX_new(TLS_server_method());
    if (!ctx) { sl_tls_err_into(why, n); return NULL; }
    SSL_CTX_set_min_proto_version(ctx, TLS1_2_VERSION);
    if (SSL_CTX_use_certificate_chain_file(ctx, cert_path) != 1 ||
        SSL_CTX_use_PrivateKey_file(ctx, key_path, SSL_FILETYPE_PEM) != 1) {
        sl_tls_err_into(why, n);
        SSL_CTX_free(ctx);
        return NULL;
    }
    if (SSL_CTX_check_private_key(ctx) != 1) {
        snprintf(why, n, "certificate/key mismatch");
        SSL_CTX_free(ctx);
        return NULL;
    }
    unsigned char sid[16];
    if (RAND_bytes(sid, sizeof(sid)) != 1) {
        memset(sid, 0, sizeof(sid));
        uintptr_t pv = (uintptr_t)ctx;
        memcpy(sid, &pv, sizeof(pv) < sizeof(sid) ? sizeof(pv) : sizeof(sid));
    }
    SSL_CTX_set_session_id_context(ctx, sid, (unsigned int)sizeof(sid));
    SSL_CTX_set_session_cache_mode(ctx, SSL_SESS_CACHE_SERVER);
    SSL_CTX_sess_set_cache_size(ctx, 20480);
    sl_tls_ctx_state *st = sl_tls_ctx_get_state(ctx);
    if (st) {
        st->is_server = 1;
        st->min_proto = TLS1_2_VERSION;
    }
    return ctx;
}

static SSL_CTX *sl_tls_client_ctx_raw(const char *ca_path, char *why, size_t n) {
    SSL_CTX *ctx = SSL_CTX_new(TLS_client_method());
    if (!ctx) { sl_tls_err_into(why, n); return NULL; }
    SSL_CTX_set_min_proto_version(ctx, TLS1_2_VERSION);
    SSL_CTX_set_verify(ctx, SSL_VERIFY_PEER, NULL);
    if (ca_path[0] != '\0') {
        if (SSL_CTX_load_verify_locations(ctx, ca_path, NULL) != 1) {
            sl_tls_err_into(why, n);
            SSL_CTX_free(ctx);
            return NULL;
        }
    } else {
        SSL_CTX_set_default_verify_paths(ctx);
    }
    sl_tls_ctx_state *st = sl_tls_ctx_get_state(ctx);
    if (st) {
        st->is_server = 0;
        st->min_proto = TLS1_2_VERSION;
    }
    return ctx;
}

SL_API sl_res_rawptr_str *sl_net_tls_server_ctx(const char *cert_path,
                                                const char *key_path) {
    sl_rt_need_fat_stack();
    char why[256];
    sl_rt_preempt_disable();
    SSL_CTX *ctx = sl_tls_server_ctx_raw(cert_path, key_path, why, sizeof(why));
    sl_rt_preempt_enable();
    if (!ctx) return sl_net_err_rawptr(why);
    return sl_net_ok_rawptr(ctx);
}

SL_API sl_res_rawptr_str *sl_net_tls_client_ctx(const char *ca_path) {
    sl_rt_need_fat_stack();
    char why[256];
    sl_rt_preempt_disable();
    SSL_CTX *ctx = sl_tls_client_ctx_raw(ca_path, why, sizeof(why));
    sl_rt_preempt_enable();
    if (!ctx) return sl_net_err_rawptr(why);
    return sl_net_ok_rawptr(ctx);
}

/* Drops a context from tls_server_ctx or tls_client_ctx. OpenSSL counts
 * references to it: every connection made from it holds one, so freeing it
 * while connections are open is safe; it goes once the last is closed. A
 * client that makes a context per connection (and the stdlib clients did)
 * must free it, or each connection leaks one -- about 1.6 KB, more with a
 * CA bundle loaded. nullptr is ignored. */
SL_API void sl_net_tls_ctx_free(void *ctxv) {
    if (!ctxv)
        return;
    sl_rt_preempt_disable();
    SSL_CTX_free((SSL_CTX *)ctxv);
    sl_rt_preempt_enable();
}

/* Returns 0 to retry, -1 shutdown, -2 a real SSL error, and -3 the
 * deadline passed. -3 rather than reusing -2 because the two need
 * different error text and callers already branch on -2 meaning "ask
 * OpenSSL what went wrong", which would report a stale or empty error
 * queue for a timeout. `u` of 0 disables the deadline entirely, so
 * sl_tls_park below is exactly the original function. */
static int sl_tls_park_until(SSL *ssl, int ssl_err, int abort_on_shutdown,
                             sl_until u) {
    int fd = SSL_get_fd(ssl);
    int rw;
    if (fd < 0) return -2;
    if (ssl_err == SSL_ERROR_WANT_READ)
        rw = SL_REACTOR_READ;
    else if (ssl_err == SSL_ERROR_WANT_WRITE)
        rw = SL_REACTOR_WRITE;
    else
        return -2;
    int w = sl_reactor_wait_until(fd, rw, abort_on_shutdown, u);
    /* -3 is this layer's timeout, so a closed fd reads as interrupted. */
    return w == -2 ? -3 : w == SL_REACTOR_CLOSED ? -1 : w;
}

static int sl_tls_park(SSL *ssl, int ssl_err, int abort_on_shutdown) {
    return sl_tls_park_until(ssl, ssl_err, abort_on_shutdown, 0);
}

/* Is this read error just "the peer went away", rather than a fault?
 *
 * A well-behaved peer sends TLS close_notify and OpenSSL reports
 * SSL_ERROR_ZERO_RETURN. Browsers routinely do NOT: Chrome closes the
 * TCP connection outright, which OpenSSL 3.x reports as SSL_ERROR_SSL
 * with reason UNEXPECTED_EOF_WHILE_READING, and older versions as
 * SSL_ERROR_SYSCALL with errno 0.
 *
 * Treating that as an error means every ordinary browser disconnect
 * surfaces as
 *
 *     recv: error:0A000126:SSL routines::unexpected eof while reading
 *
 * which is alarming, entirely normal, and would bury real failures in
 * any server's logs. It is a truncation attack only if the application
 * cares about a length it cannot otherwise verify; HTTP/2 frames each
 * carry their own length and an incomplete one is already rejected, so
 * here it is simply end-of-stream. */
static int sl_tls_clean_eof(int ssl_err) {
    if (ssl_err == SSL_ERROR_ZERO_RETURN)
        return 1;
    if (ssl_err == SSL_ERROR_SYSCALL && errno == 0)
        return 1; /* pre-3.0 spelling of the same event */
    if (ssl_err == SSL_ERROR_SSL) {
        unsigned long e = ERR_peek_error();
        int r = (int)ERR_GET_REASON(e);
        int clean = 0;
#ifdef SSL_R_UNEXPECTED_EOF_WHILE_READING
        /* Peer closed the TCP connection instead of sending
           close_notify. Every browser does this. */
        if (r == SSL_R_UNEXPECTED_EOF_WHILE_READING)
            clean = 1;
#endif
#ifdef SSL_R_SHUTDOWN_WHILE_IN_INIT
        /* Peer closed DURING the handshake. Browsers preconnect: Chrome
           opens a spare connection it may never need and drops it,
           sometimes mid-handshake. Also ordinary, and reporting it as a
           fault made the browser test fail about one run in six -- an
           intermittent that only showed up once the run count went past
           the four I had originally checked. */
        if (r == SSL_R_SHUTDOWN_WHILE_IN_INIT)
            clean = 1;
#endif
        if (clean) {
            ERR_clear_error(); /* consumed: leaving it queued would make
                                  the NEXT unrelated failure report this
                                  one's text instead of its own */
            return 1;
        }
    }
    return 0;
}

/* SSL_get_error reads this thread's error queue, so every SSL call whose
 * result it judges starts by emptying it. Otherwise an error another
 * task left there (a certificate that would not load, a handshake that
 * failed) turns "wait for the socket" into a fatal error, and drops a
 * connection that is fine. */

/* 0 done, -1 interrupted, -2 an SSL error, -3 the deadline (u of 0:
 * none). */
static int sl_tls_handshake_until(SSL *ssl, int server, sl_until u) {
    for (;;) {
        ERR_clear_error();
        int n = server ? SSL_accept(ssl) : SSL_connect(ssl);
        if (n == 1) return 0;
        int err = SSL_get_error(ssl, n);
        int w = sl_tls_park_until(ssl, err, 1, u);
        if (w == 0) continue;
        if (w == -1) return -1;
        if (w == -3) return -3;
        return -2;
    }
}

static int sl_tls_handshake(SSL *ssl, int server) {
    return sl_tls_handshake_until(ssl, server, 0);
}

/* NULL when the handshake's client is acceptable, else why not. A context
 * that requires client certificates (tls_ctx_require_client) must see one,
 * and one that verifies: OpenSSL completes the handshake without a
 * certificate when the verify mode lacks FAIL_IF_NO_PEER_CERT. */
static char *sl_tls_check_client(SSL *ssl) {
    if (!(SSL_get_verify_mode(ssl) & SSL_VERIFY_PEER))
        return NULL;
    X509 *peer = SSL_get_peer_certificate(ssl);
    if (!peer)
        return sl_strdup("client certificate required");
    X509_free(peer);
    if (SSL_get_verify_result(ssl) != X509_V_OK)
        return sl_tls_last_error();
    return NULL;
}

SL_API sl_res_rawptr_str *sl_net_tls_accept(int lfd, void *ctxv) {
    sl_rt_need_fat_stack();
    int cfd;
    for (;;) {
        cfd = accept(lfd, NULL, NULL);
        if (cfd >= 0) break;
        if (errno != EAGAIN && errno != EWOULDBLOCK)
            return sl_net_err_rawptr(strerror(errno));
        if (sl_net_user_nonblock_contains((void *)(intptr_t)lfd))
            return sl_net_err_rawptr("would block");
        if (sl_reactor_wait(lfd, SL_REACTOR_READ, 1) < 0)
            return sl_net_err_rawptr("interrupted");
    }
    sl_net_set_nonblocking(cfd);
    sl_rt_preempt_disable();
    SSL *ssl = sl_tls_ssl_new_locked((SSL_CTX *)ctxv);
    sl_rt_preempt_enable();
    if (!ssl) {
        close(cfd);
        return sl_net_err_rawptr_take(sl_tls_last_error());
    }
    sl_tls_attach_mu(ssl);
    SSL_set_fd(ssl, cfd);
    SSL_set_mode(ssl, SSL_MODE_ENABLE_PARTIAL_WRITE);
    int hs = sl_tls_handshake(ssl, 1);
    if (hs == 0) {
        char *why = sl_tls_check_client(ssl);
        if (why) {
            SSL_free(ssl);
            close(cfd);
            return sl_net_err_rawptr_take(why);
        }
    }
    if (hs != 0) {
        char *m = hs == -1 ? sl_strdup("interrupted") : sl_tls_last_error();
        SSL_free(ssl);
        close(cfd);
        return sl_net_err_rawptr_take(m);
    }
    return sl_net_ok_rawptr(ssl);
}

/* Server-side TLS handshake on an fd from net.accept, bounded by `u`.
 * On error the fd is NOT closed: the caller accepted it and still owns
 * it. On success `tls_close` owns and closes it. */
SL_API sl_res_rawptr_str *sl_net_tls_accept_fd(int cfd, void *ctxv,
                                               sl_until u) {
    sl_rt_need_fat_stack();
    if (cfd < 0)
        return sl_net_err_rawptr("bad file descriptor");
    if (!ctxv)
        return sl_net_err_rawptr("nil TLS context");
    if (u && sl_until_hit(u))
        return sl_net_err_rawptr("timeout");
    sl_net_set_nonblocking(cfd);
    sl_rt_preempt_disable();
    SSL *ssl = sl_tls_ssl_new_locked((SSL_CTX *)ctxv);
    sl_rt_preempt_enable();
    if (!ssl)
        return sl_net_err_rawptr_take(sl_tls_last_error());
    sl_tls_attach_mu(ssl);
    SSL_set_fd(ssl, cfd);
    SSL_set_mode(ssl, SSL_MODE_ENABLE_PARTIAL_WRITE);
    int hs = sl_tls_handshake_until(ssl, 1, u);
    if (hs == 0) {
        char *why = sl_tls_check_client(ssl);
        if (why) {
            SSL_free(ssl);
            return sl_net_err_rawptr_take(why);
        }
        return sl_net_ok_rawptr(ssl);
    }
    char *m = hs == -1   ? sl_strdup("interrupted")
              : hs == -3 ? sl_strdup("timeout")
                         : sl_tls_last_error();
    SSL_free(ssl);
    return sl_net_err_rawptr_take(m);
}

/* Remote peer IP address ("127.0.0.1", "::1", ...) for an SSL handle,
 * or "" if unavailable. Normalises IPv4-mapped IPv6 addresses to IPv4. */
SL_API const char *sl_net_tls_peer(void *sslv) {
    SSL *ssl = (SSL *)sslv;
    if (!ssl)
        return sl_strdup("");
    sl_rt_preempt_disable();
    int fd = SSL_get_fd(ssl);
    sl_rt_preempt_enable();
    if (fd < 0)
        return sl_strdup("");
    struct sockaddr_storage ss;
    socklen_t slen = sizeof(ss);
    if (getpeername(fd, (struct sockaddr *)&ss, &slen) != 0)
        return sl_strdup("");
    char buf[INET6_ADDRSTRLEN];
    if (ss.ss_family == AF_INET) {
        const struct sockaddr_in *sin = (const struct sockaddr_in *)&ss;
        if (inet_ntop(AF_INET, &sin->sin_addr, buf, sizeof(buf)))
            return sl_strdup(buf);
    } else if (ss.ss_family == AF_INET6) {
        const struct sockaddr_in6 *sin6 = (const struct sockaddr_in6 *)&ss;
        if (IN6_IS_ADDR_V4MAPPED(&sin6->sin6_addr)) {
            struct in_addr v4;
            memcpy(&v4, &sin6->sin6_addr.s6_addr[12], 4);
            if (inet_ntop(AF_INET, &v4, buf, sizeof(buf)))
                return sl_strdup(buf);
        }
        if (inet_ntop(AF_INET6, &sin6->sin6_addr, buf, sizeof(buf)))
            return sl_strdup(buf);
    }
    return sl_strdup("");
}

/* The client half shared by tls_dial and tls_upgrade: handshake on a
 * connected fd, verifying chain and hostname. Never closes the fd. */
static sl_res_rawptr_str *sl_tls_client_on_fd(int fd, const char *host,
                                              void *ctxv, sl_until u) {
    SSL_CTX *ctx = (SSL_CTX *)ctxv;
    sl_rt_preempt_disable();
    SSL *ssl = sl_tls_ssl_new_locked(ctx);
    if (ssl) {
        sl_tls_ctx_state *st = sl_tls_ctx_get_state(ctx);
        if (st) {
            pthread_mutex_lock(&st->mu);
            if (st->client_sess_cache && host && host[0]) {
                for (sl_tls_client_sess *cs = st->client_sessions; cs; cs = cs->next) {
                    if (strcasecmp(cs->host, host) == 0 && cs->sess) {
                        SSL_set_session(ssl, cs->sess);
                        break;
                    }
                }
            }
            if (st->client_request_ocsp) {
                SSL_set_tlsext_status_type(ssl, TLSEXT_STATUSTYPE_ocsp);
            }
            pthread_mutex_unlock(&st->mu);
        }
    }
    sl_rt_preempt_enable();
    if (!ssl) return sl_net_err_rawptr_take(sl_tls_last_error());
    sl_tls_attach_mu(ssl);
    SSL_set_fd(ssl, fd);
    SSL_set_mode(ssl, SSL_MODE_ENABLE_PARTIAL_WRITE);
    SSL_set1_host(ssl, host);
    SSL_set_tlsext_host_name(ssl, host);
    int hs = sl_tls_handshake_until(ssl, 0, u);
    if (hs != 0 || SSL_get_verify_result(ssl) != X509_V_OK) {
        char *m = hs == -1   ? sl_strdup("interrupted")
                  : hs == -3 ? sl_strdup("timeout")
                             : sl_tls_last_error();
        SSL_free(ssl);
        return sl_net_err_rawptr_take(m);
    }
    return sl_net_ok_rawptr(ssl);
}

/* tls_dial and tls_dial_until: connect as net.dial does, trying every
 * resolved address in turn, then handshake and verify. The deadline, when
 * set, covers the lookup, the connect and the handshake together; an
 * unreachable host used to hold tls_dial for the OS connect timeout. */
static sl_res_rawptr_str *sl_net_tls_dial_u(const char *host, int port,
                                            void *ctxv, sl_until u) {
    sl_rt_need_fat_stack();
    sl_res_i32_str *dr = sl_net_dial_u(host, port, u);
    /* The wrapper is this function's (a raw block: releasing it frees just
       the wrapper). It leaked on every TLS dial. The error text is copied
       into the new result (sl_net_err_rawptr), so the wrapper's own copy
       is released with it. */
    if (!dr->ok) {
        sl_res_rawptr_str *er = sl_net_err_rawptr(dr->e);
        sl_release_str((void *)dr->e);
        sl_release(dr);
        return er;
    }
    int fd = (int)dr->v;
    sl_release(dr);
    sl_res_rawptr_str *r = sl_tls_client_on_fd(fd, host, ctxv, u);
    if (!r->ok) {
        sl_reactor_forget(fd);
        close(fd);
    }
    return r;
}

SL_API sl_res_rawptr_str *sl_net_tls_dial(const char *host, int port,
                                          void *ctxv) {
    return sl_net_tls_dial_u(host, port, ctxv, 0);
}

SL_API sl_res_rawptr_str *sl_net_tls_dial_until(const char *host, int port,
                                                void *ctxv, sl_until u) {
    return sl_net_tls_dial_u(host, port, ctxv, u);
}

/* STARTTLS: a TLS client handshake on a socket that is already connected
 * and has already spoken cleartext -- Postgres (SSLRequest), SMTP, IMAP.
 * Verification is the same as tls_dial's, hostname included; the host is
 * a separate argument because an fd does not remember what was dialled.
 *
 * On failure the fd is NOT closed: the caller dialled it and still owns
 * it. On success it belongs to the returned handle, and tls_close closes
 * it. The caller must not have read past the server's go-ahead -- bytes a
 * man in the middle queued behind it would otherwise be trusted as if
 * they had arrived inside TLS (CVE-2021-23222 in libpq). */
static sl_res_rawptr_str *sl_net_tls_upgrade_u(int fd, const char *host,
                                               void *ctxv, sl_until u) {
    sl_rt_need_fat_stack();
    if (fd < 0) return sl_net_err_rawptr("bad file descriptor");
    sl_net_set_nonblocking(fd);
    return sl_tls_client_on_fd(fd, host, ctxv, u);
}

SL_API sl_res_rawptr_str *sl_net_tls_upgrade(int fd, const char *host,
                                             void *ctxv) {
    return sl_net_tls_upgrade_u(fd, host, ctxv, 0);
}

/* tls_upgrade with a deadline on the handshake: "timeout" when it passes,
 * the fd still the caller's to close, as for any failure. */
SL_API sl_res_rawptr_str *sl_net_tls_upgrade_until(int fd, const char *host,
                                                   void *ctxv, sl_until u) {
    return sl_net_tls_upgrade_u(fd, host, ctxv, u);
}

/* See sl_net_send_u in sl_net.c for the partial-write contract a
 * "timeout" carries: bytes may already be on the wire, so the session
 * must be closed rather than retried. */
static sl_res_i32_str *sl_net_tls_send_u(void *sslv, sl_bytes *data,
                                         sl_until u) {
    sl_rt_need_fat_stack();
    SSL *ssl = (SSL *)sslv;
    long long off = 0;
    if (u && sl_until_hit(u) && data->len > 0)
        return sl_net_err_i32("timeout");
    while (off < data->len) {
        pthread_mutex_t *mu = sl_tls_ssl_lock(ssl);
        ERR_clear_error();
        int n = SSL_write(ssl, data->ptr + off, (int)(data->len - off));
        if (n > 0) {
            sl_tls_ssl_unlock(mu);
            off += n;
            continue;
        }
        int err = SSL_get_error(ssl, n);
        int fd = SSL_get_fd(ssl);
        char errbuf[256];
        int fatal = (err != SSL_ERROR_WANT_READ && err != SSL_ERROR_WANT_WRITE);
        if (fatal) sl_tls_err_into(errbuf, sizeof(errbuf));
        sl_tls_ssl_unlock(mu);
        if (fatal) return sl_net_err_i32(errbuf);
        if (fd < 0) return sl_net_err_i32("bad file descriptor");
        int rw = (err == SSL_ERROR_WANT_READ) ? SL_REACTOR_READ : SL_REACTOR_WRITE;
        int w = sl_reactor_wait_until(fd, rw, 0, u);
        if (w == 0) continue;
        if (w == -2) return sl_net_err_i32("timeout");
        return sl_net_err_i32("closed");
    }
    return sl_net_ok_i32((int32_t)data->len);
}

SL_API sl_res_i32_str *sl_net_tls_send(void *sslv, sl_bytes *data) {
    return sl_net_tls_send_u(sslv, data, 0);
}

SL_API sl_res_i32_str *sl_net_tls_send_until(void *sslv, sl_bytes *data,
                                             sl_until u) {
    return sl_net_tls_send_u(sslv, data, u);
}

/* net.send_file over TLS: the file through one pooled chunk, encrypted
 * by OpenSSL. A WANT_WRITE retry passes SSL_write the same buffer and
 * length, as OpenSSL requires; the chunk is held until it is all out. */
static sl_res_int_str *sl_net_tls_send_file_u(void *sslv, int file,
                                              long long off, long long count,
                                              sl_until u) {
    sl_rt_need_fat_stack();
    SSL *ssl = (SSL *)sslv;
    const char *msg = NULL;
    long long want = sl_sendfile_span(file, off, count, &msg);
    if (want < 0) return sl_sendfile_err(msg);
    if (want == 0) return sl_sendfile_ok(0);
    if (u && sl_until_hit(u)) return sl_sendfile_err("timeout");
    unsigned char *buf = (unsigned char *)sl_recv_buf_get(SL_SENDFILE_CHUNK);
    long long sent = 0;
    while (sent < want) {
        long long step = want - sent;
        if (step > SL_SENDFILE_CHUNK) step = SL_SENDFILE_CHUNK;
        ssize_t got = pread(file, buf, (size_t)step, (off_t)(off + sent));
        if (got < 0 && errno == EINTR) continue;
        if (got < 0) {
            int e = errno; sl_recv_buf_put(buf);
            return sl_sendfile_err(strerror(e));
        }
        if (got == 0) break;              /* the file ended early */
        int done = 0;
        while (done < got) {
            pthread_mutex_t *mu = sl_tls_ssl_lock(ssl);
            ERR_clear_error();
            int n = SSL_write(ssl, buf + done, (int)(got - done));
            if (n > 0) {
                sl_tls_ssl_unlock(mu);
                done += n;
                continue;
            }
            int err = SSL_get_error(ssl, n);
            int fd = SSL_get_fd(ssl);
            char errbuf[256];
            int fatal = (err != SSL_ERROR_WANT_READ && err != SSL_ERROR_WANT_WRITE);
            if (fatal) sl_tls_err_into(errbuf, sizeof(errbuf));
            sl_tls_ssl_unlock(mu);
            if (fatal) {
                sl_recv_buf_put(buf);
                return sl_sendfile_err(errbuf);
            }
            if (fd < 0) {
                sl_recv_buf_put(buf);
                return sl_sendfile_err("bad file descriptor");
            }
            int rw = (err == SSL_ERROR_WANT_READ) ? SL_REACTOR_READ : SL_REACTOR_WRITE;
            int w = sl_reactor_wait_until(fd, rw, 0, u);
            if (w == 0) continue;
            sl_recv_buf_put(buf);
            if (w == -2) return sl_sendfile_err("timeout");
            return sl_sendfile_err("closed");
        }
        sent += got;
    }
    sl_recv_buf_put(buf);
    return sl_sendfile_ok(sent);
}

SL_API sl_res_int_str *sl_net_tls_send_file(void *sslv, int file,
                                            long long off, long long count) {
    return sl_net_tls_send_file_u(sslv, file, off, count, 0);
}

SL_API sl_res_int_str *sl_net_tls_send_file_until(void *sslv, int file,
                                                  long long off,
                                                  long long count, sl_until u) {
    return sl_net_tls_send_file_u(sslv, file, off, count, u);
}

static sl_res_bytes_str *sl_net_tls_recv_u(void *sslv, int max, sl_until u) {
    sl_rt_need_fat_stack();
    if (u && sl_until_hit(u))
        return sl_net_err_bytes("timeout");
    if (max <= 0) max = 4096;
    SSL *ssl = (SSL *)sslv;
    unsigned char *scratch = (unsigned char *)sl_recv_buf_get((size_t)max);
    /* As in sl_net_recv_u: the result is built after the data is in,
     * never held across the park (sl_net_recv_bytes says why). */
    for (;;) {
        pthread_mutex_t *mu = sl_tls_ssl_lock(ssl);
        ERR_clear_error();
        int n = SSL_read(ssl, scratch, max);
        if (n > 0) {
            sl_tls_ssl_unlock(mu);
            sl_bytes *b = sl_net_recv_bytes(scratch, n);
            sl_recv_buf_put(scratch);
            return sl_net_ok_bytes(b);
        }
        int err = SSL_get_error(ssl, n);
        if (sl_tls_clean_eof(err)) {
            sl_tls_ssl_unlock(mu);
            /* Zero bytes is how this API already spells end-of-stream on
               the plain path, so callers need no new case. */
            sl_bytes *b = sl_net_recv_bytes(scratch, 0);
            sl_recv_buf_put(scratch);
            return sl_net_ok_bytes(b);
        }
        int fd = SSL_get_fd(ssl);
        char errbuf[256];
        int fatal = (err != SSL_ERROR_WANT_READ && err != SSL_ERROR_WANT_WRITE);
        if (fatal) sl_tls_err_into(errbuf, sizeof(errbuf));
        sl_tls_ssl_unlock(mu);
        if (fatal) {
            sl_recv_buf_put(scratch);
            return sl_net_err_bytes(errbuf);
        }
        if (fd < 0) {
            sl_recv_buf_put(scratch);
            return sl_net_err_bytes("bad file descriptor");
        }
        int rw = (err == SSL_ERROR_WANT_READ) ? SL_REACTOR_READ : SL_REACTOR_WRITE;
        int w = sl_reactor_wait_until(fd, rw, 1, u);
        if (w == 0) continue;
        sl_recv_buf_put(scratch);
        if (w == SL_REACTOR_CLOSED || w == -1) return sl_net_err_bytes("interrupted");
        if (w == -2) return sl_net_err_bytes("timeout");
        return sl_net_err_bytes("closed");
    }
}

SL_API sl_res_bytes_str *sl_net_tls_recv(void *sslv, int max) {
    return sl_net_tls_recv_u(sslv, max, 0);
}

SL_API sl_res_bytes_str *sl_net_tls_recv_until(void *sslv, int max,
                                               sl_until u) {
    return sl_net_tls_recv_u(sslv, max, u);
}

/* Forward declaration for ALPN propagation to SNI leaf contexts. */
static int sl_alpn_select_cb(SSL *ssl, const unsigned char **out,
                             unsigned char *outlen,
                             const unsigned char *in, unsigned int inlen,
                             void *arg);

/* Copy verify, session, protocol version, cipher, OCSP, and ALPN settings
 * from `src` to `dst`. Caller holds preempt_disable (and src's state lock if
 * src is live). */
static void sl_tls_copy_policy(SSL_CTX *dst, SSL_CTX *src, sl_tls_ctx_state *sst) {
    SSL_CTX_set_verify(dst, SSL_CTX_get_verify_mode(src),
                       SSL_CTX_get_verify_callback(src));
    X509_STORE *store = SSL_CTX_get_cert_store(src);
    if (store)
        SSL_CTX_set1_verify_cert_store(dst, store);
    SSL_CTX_set_session_cache_mode(dst, SSL_CTX_get_session_cache_mode(src));
    if (SSL_CTX_get_options(src) & SSL_OP_NO_TICKET)
        SSL_CTX_set_options(dst, SSL_OP_NO_TICKET);
    else
        SSL_CTX_clear_options(dst, SSL_OP_NO_TICKET);
    if (SSL_CTX_get_options(src) & SSL_OP_CIPHER_SERVER_PREFERENCE)
        SSL_CTX_set_options(dst, SSL_OP_CIPHER_SERVER_PREFERENCE);
    if (!sst) return;
    if (sst->mtls)
        SSL_CTX_set_num_tickets(dst, 0);
    if (sst->min_proto > 0)
        SSL_CTX_set_min_proto_version(dst, sst->min_proto);
    if (sst->max_proto > 0)
        SSL_CTX_set_max_proto_version(dst, sst->max_proto);
    if (sst->tls12_ciphers)
        SSL_CTX_set_cipher_list(dst, sst->tls12_ciphers);
    if (sst->tls13_ciphers)
        SSL_CTX_set_ciphersuites(dst, sst->tls13_ciphers);
    if (sst->alpn && sst->alpn->wire)
        SSL_CTX_set_alpn_select_cb(dst, sl_alpn_select_cb, sst->alpn);
    if (sst->ocsp_der && sst->ocsp_len > 0) {
        sl_tls_ctx_state *dst_st = sl_tls_ctx_get_state(dst);
        if (dst_st) {
            unsigned char *cp = (unsigned char *)malloc(sst->ocsp_len);
            if (cp) {
                memcpy(cp, sst->ocsp_der, sst->ocsp_len);
                free(dst_st->ocsp_der);
                dst_st->ocsp_der = cp;
                dst_st->ocsp_len = sst->ocsp_len;
                SSL_CTX_set_tlsext_status_cb(dst, sl_tls_ocsp_cb);
            }
        }
    }
}

SL_API sl_res_bool_str *sl_net_tls_ctx_require_client(void *ctxv,
                                                      const char *ca_path) {
    sl_rt_need_fat_stack();
    SSL_CTX *ctx = (SSL_CTX *)ctxv;
    if (!ctx) return sl_net_err_bool("nil tls context");
    char why[256];
    int ok = 1;
    sl_rt_preempt_disable();
    sl_tls_ctx_state *st = sl_tls_ctx_get_state(ctx);
    if (st) pthread_mutex_lock(&st->mu);
    SSL_CTX_set_verify(ctx, SSL_VERIFY_PEER | SSL_VERIFY_FAIL_IF_NO_PEER_CERT,
                       NULL);
    /* Disable both session cache and stateless tickets on mTLS contexts so
     * client certificate verification is never bypassed via resumption. */
    SSL_CTX_set_session_cache_mode(ctx, SSL_SESS_CACHE_OFF);
    SSL_CTX_set_options(ctx, SSL_OP_NO_TICKET);
    SSL_CTX_set_num_tickets(ctx, 0);
    if (st) st->mtls = 1;
    if (SSL_CTX_load_verify_locations(ctx, ca_path, NULL) != 1) {
        sl_tls_err_into(why, sizeof(why));
        ok = 0;
    } else if (st) {
        for (sl_sni_cert *list = st->sni; list; list = list->next)
            sl_tls_copy_policy(list->ctx, ctx, st);
    }
    if (st) pthread_mutex_unlock(&st->mu);
    sl_rt_preempt_enable();
    if (!ok) return sl_net_err_bool(why);
    return sl_net_ok_bool(true);
}

SL_API sl_res_bool_str *sl_net_tls_ctx_use_cert(void *ctxv, const char *cert,
                                               const char *key) {
    sl_rt_need_fat_stack();
    SSL_CTX *ctx = (SSL_CTX *)ctxv;
    if (!ctx) return sl_net_err_bool("nil tls context");
    char why[256];
    int ok = 1;
    sl_rt_preempt_disable();
    sl_tls_ctx_state *st = sl_tls_ctx_get_state(ctx);
    if (st) pthread_mutex_lock(&st->mu);
    if (SSL_CTX_use_certificate_chain_file(ctx, cert) != 1 ||
        SSL_CTX_use_PrivateKey_file(ctx, key, SSL_FILETYPE_PEM) != 1) {
        sl_tls_err_into(why, sizeof(why));
        ok = 0;
    } else if (SSL_CTX_check_private_key(ctx) != 1) {
        snprintf(why, sizeof(why), "certificate/key mismatch");
        ok = 0;
    }
    if (st) pthread_mutex_unlock(&st->mu);
    sl_rt_preempt_enable();
    if (!ok) return sl_net_err_bool(why);
    return sl_net_ok_bool(true);
}

/* Zero-downtime reload from PEM files: validates on a staging context first
 * so a bad/mismatched renewal leaves the live context untouched. */
SL_API sl_res_bool_str *sl_net_tls_ctx_reload_cert(void *ctxv,
                                                   const char *cert,
                                                   const char *key) {
    sl_rt_need_fat_stack();
    SSL_CTX *ctx = (SSL_CTX *)ctxv;
    if (!ctx) return sl_net_err_bool("nil tls context");
    char why[256];
    int ok = 1;
    sl_rt_preempt_disable();
    SSL_CTX *stage = sl_tls_server_ctx_raw(cert, key, why, sizeof(why));
    if (!stage) {
        ok = 0;
    } else {
        SSL_CTX_free(stage);
        sl_tls_ctx_state *st = sl_tls_ctx_get_state(ctx);
        if (st) pthread_mutex_lock(&st->mu);
        if (SSL_CTX_use_certificate_chain_file(ctx, cert) != 1 ||
            SSL_CTX_use_PrivateKey_file(ctx, key, SSL_FILETYPE_PEM) != 1 ||
            SSL_CTX_check_private_key(ctx) != 1) {
            sl_tls_err_into(why, sizeof(why));
            ok = 0;
        }
        if (st) pthread_mutex_unlock(&st->mu);
    }
    sl_rt_preempt_enable();
    if (!ok) return sl_net_err_bool(why);
    return sl_net_ok_bool(true);
}

/* Zero-downtime reload of default certificate chain + private key from
 * in-memory PEM strings (e.g. ACME renewals). Validates on a staging context
 * before mutating the live context. */
SL_API sl_res_bool_str *sl_net_tls_ctx_use_cert_pem(void *ctxv,
                                                    const char *chain_pem,
                                                    const char *key_pem) {
    sl_rt_need_fat_stack();
    SSL_CTX *ctx = (SSL_CTX *)ctxv;
    if (!ctx) return sl_net_err_bool("nil tls context");
    char why[256];
    int ok = 1;
    sl_rt_preempt_disable();
    SSL_CTX *stage = SSL_CTX_new(TLS_server_method());
    if (!stage) {
        sl_tls_err_into(why, sizeof(why));
        ok = 0;
    } else {
        ok = sl_tls_load_pem_into_ctx(stage, chain_pem, key_pem, why, sizeof(why));
        SSL_CTX_free(stage);
        if (ok) {
            sl_tls_ctx_state *st = sl_tls_ctx_get_state(ctx);
            if (st) pthread_mutex_lock(&st->mu);
            ok = sl_tls_load_pem_into_ctx(ctx, chain_pem, key_pem, why, sizeof(why));
            if (st) pthread_mutex_unlock(&st->mu);
        }
    }
    sl_rt_preempt_enable();
    if (!ok) return sl_net_err_bool(why);
    return sl_net_ok_bool(true);
}

static int sl_tls_sni_cb(SSL *ssl, int *ad, void *arg) {
    (void)ad;
    (void)arg;
    const char *name = SSL_get_servername(ssl, TLSEXT_NAMETYPE_host_name);
    if (!name)
        return SSL_TLSEXT_ERR_OK;
    SSL_CTX *base = SSL_get_SSL_CTX(ssl);
    sl_tls_ctx_state *st = sl_tls_ctx_get_state(base);
    if (!st)
        return SSL_TLSEXT_ERR_OK;
    pthread_mutex_lock(&st->mu);
    for (sl_sni_cert *list = st->sni; list; list = list->next) {
        if (strcasecmp(list->host, name) == 0) {
            SSL_set_SSL_CTX(ssl, list->ctx);
            pthread_mutex_unlock(&st->mu);
            return SSL_TLSEXT_ERR_OK;
        }
    }
    pthread_mutex_unlock(&st->mu);
    return SSL_TLSEXT_ERR_OK;
}

/* Install or atomically replace an SNI leaf context on `base`. Caller holds
 * preempt_disable and owns `leaf` (consumed on success, freed on error). */
static int sl_tls_install_sni_leaf(SSL_CTX *base, const char *host,
                                   SSL_CTX *leaf, char *why, size_t n) {
    sl_tls_ctx_state *st = sl_tls_ctx_get_state(base);
    if (!st) {
        SSL_CTX_free(leaf);
        snprintf(why, n, "out of memory");
        return 0;
    }
    pthread_mutex_lock(&st->mu);
    sl_tls_copy_policy(leaf, base, st);
    for (sl_sni_cert *cur = st->sni; cur; cur = cur->next) {
        if (strcasecmp(cur->host, host) == 0) {
            SSL_CTX *old = cur->ctx;
            cur->ctx = leaf;
            pthread_mutex_unlock(&st->mu);
            /* OpenSSL refcounting keeps `old` alive for active SSLs. */
            SSL_CTX_free(old);
            return 1;
        }
    }
    sl_sni_cert *ent = (sl_sni_cert *)malloc(sizeof(sl_sni_cert));
    if (!ent) {
        pthread_mutex_unlock(&st->mu);
        SSL_CTX_free(leaf);
        snprintf(why, n, "out of memory");
        return 0;
    }
    ent->host = strdup(host);
    if (!ent->host) {
        pthread_mutex_unlock(&st->mu);
        free(ent);
        SSL_CTX_free(leaf);
        snprintf(why, n, "out of memory");
        return 0;
    }
    ent->ctx = leaf;
    ent->next = st->sni;
    st->sni = ent;
    SSL_CTX_set_tlsext_servername_callback(base, sl_tls_sni_cb);
    pthread_mutex_unlock(&st->mu);
    return 1;
}

SL_API sl_res_bool_str *sl_net_tls_ctx_add_sni(void *ctxv, const char *host,
                                              const char *cert,
                                              const char *key) {
    sl_rt_need_fat_stack();
    SSL_CTX *base = (SSL_CTX *)ctxv;
    if (!base) return sl_net_err_bool("nil tls context");
    if (!host || !host[0]) return sl_net_err_bool("empty SNI hostname");
    char why[256];
    int ok = 1;
    sl_rt_preempt_disable();
    SSL_CTX *leaf = sl_tls_server_ctx_raw(cert, key, why, sizeof(why));
    if (!leaf) {
        ok = 0;
    } else {
        ok = sl_tls_install_sni_leaf(base, host, leaf, why, sizeof(why));
    }
    sl_rt_preempt_enable();
    if (!ok) return sl_net_err_bool(why);
    return sl_net_ok_bool(true);
}

/* Zero-downtime SNI add/replace from in-memory PEM strings. */
SL_API sl_res_bool_str *sl_net_tls_ctx_set_sni_pem(void *ctxv, const char *host,
                                                   const char *chain_pem,
                                                   const char *key_pem) {
    sl_rt_need_fat_stack();
    SSL_CTX *base = (SSL_CTX *)ctxv;
    if (!base) return sl_net_err_bool("nil tls context");
    if (!host || !host[0]) return sl_net_err_bool("empty SNI hostname");
    char why[256];
    int ok = 1;
    sl_rt_preempt_disable();
    SSL_CTX *leaf = SSL_CTX_new(TLS_server_method());
    if (!leaf) {
        sl_tls_err_into(why, sizeof(why));
        ok = 0;
    } else {
        SSL_CTX_set_min_proto_version(leaf, TLS1_2_VERSION);
        ok = sl_tls_load_pem_into_ctx(leaf, chain_pem, key_pem, why, sizeof(why));
        if (!ok) {
            SSL_CTX_free(leaf);
        } else {
            ok = sl_tls_install_sni_leaf(base, host, leaf, why, sizeof(why));
        }
    }
    sl_rt_preempt_enable();
    if (!ok) return sl_net_err_bool(why);
    return sl_net_ok_bool(true);
}

SL_API bool sl_net_tls_idle_alive(void *sslv) {
    SSL *ssl = (SSL *)sslv;
    if (!ssl) return false;
    pthread_mutex_t *mu = sl_tls_ssl_lock(ssl);
    int fd = SSL_get_fd(ssl);
    int pending = fd >= 0 ? SSL_pending(ssl) : -1;
    sl_tls_ssl_unlock(mu);
    if (fd < 0 || pending > 0) return false;
    return sl_net_idle_alive(fd);
}

SL_API void sl_net_tls_close(void *sslv) {
    sl_rt_need_fat_stack();
    SSL *ssl = (SSL *)sslv;
    if (!ssl) return;
    sl_rt_preempt_disable();
    int fd = SSL_get_fd(ssl);
    SSL_shutdown(ssl);
    SSL_free(ssl);
    sl_rt_preempt_enable();
    if (fd >= 0) {
        sl_reactor_forget(fd);
        close(fd);
    }
}

/* ---- ALPN (RFC 7301) ------------------------------------------------
 *
 * HTTP/2 over TLS is negotiated here, not in-band: the client offers a
 * protocol list in the handshake and the server picks one. Without this
 * a client that speaks h2 silently falls back to HTTP/1.1, which looks
 * like "h2 doesn't work" with no error anywhere.
 *
 * Protocol lists are stored on the wire as length-prefixed items
 * ("\x02h2\x08http/1.1"), but that is a bad shape for a slang caller,
 * so these take a comma-separated string ("h2,http/1.1") and do the
 * conversion here. */

/* Convert "h2,http/1.1" to the wire form. Returns malloc'd bytes and
 * sets *outlen, or NULL if any item is empty or longer than 255. */
static unsigned char *sl_alpn_wire(const char *csv, unsigned int *outlen) {
    size_t n = strlen(csv);
    unsigned char *buf = (unsigned char *)malloc(n + 2);
    if (!buf) return NULL;
    size_t w = 0, start = 0;
    for (size_t i = 0; i <= n; i++) {
        if (i == n || csv[i] == ',') {
            size_t itemlen = i - start;
            if (itemlen == 0 || itemlen > 255) { free(buf); return NULL; }
            buf[w++] = (unsigned char)itemlen;
            memcpy(buf + w, csv + start, itemlen);
            w += itemlen;
            start = i + 1;
        }
    }
    *outlen = (unsigned int)w;
    return buf;
}

/* Server-side selection callback. SSL_select_next_proto picks the first
 * of OUR list that the client also offered -- server preference, which
 * is what lets an operator decide h2 beats http/1.1 rather than leaving
 * it to the client. */
static int sl_alpn_select_cb(SSL *ssl, const unsigned char **out,
                             unsigned char *outlen,
                             const unsigned char *in, unsigned int inlen,
                             void *arg) {
    (void)ssl;
    sl_alpn_list *l = (sl_alpn_list *)arg;
    if (!l || !l->wire) return SSL_TLSEXT_ERR_NOACK;
    unsigned char *chosen = NULL;
    if (SSL_select_next_proto(&chosen, outlen, l->wire, l->len, in, inlen) !=
        OPENSSL_NPN_NEGOTIATED)
        return SSL_TLSEXT_ERR_NOACK;   /* no overlap: proceed without ALPN */
    *out = chosen;
    return SSL_TLSEXT_ERR_OK;
}

/* Offer a protocol list on a CLIENT context, or advertise one on a
 * SERVER context. The list is owned by the context for its lifetime. */
SL_API sl_res_bool_str *sl_net_tls_ctx_alpn(void *ctxv, const char *protos) {
    sl_rt_need_fat_stack();
    SSL_CTX *ctx = (SSL_CTX *)ctxv;
    if (!ctx) return sl_net_err_bool("nil TLS context");
    if (!protos || !protos[0]) return sl_net_err_bool("empty protocol list");
    sl_rt_preempt_disable();
    unsigned int wlen = 0;
    unsigned char *wire = sl_alpn_wire(protos, &wlen);
    if (!wire) {
        sl_rt_preempt_enable();
        return sl_net_err_bool("bad ALPN list (items must be 1..255 bytes)");
    }

    /* Client side: this is the offer sent in the ClientHello. Harmless on
     * a server context, where the select callback below does the work. */
    if (SSL_CTX_set_alpn_protos(ctx, wire, wlen) != 0) {
        free(wire);
        sl_rt_preempt_enable();
        return sl_net_err_bool("SSL_CTX_set_alpn_protos failed");
    }

    sl_alpn_list *l = (sl_alpn_list *)malloc(sizeof(sl_alpn_list));
    if (!l) {
        free(wire);
        sl_rt_preempt_enable();
        return sl_net_err_bool("out of memory");
    }
    l->wire = wire;
    l->len = wlen;
    sl_tls_ctx_state *st = sl_tls_ctx_get_state(ctx);
    if (st) {
        pthread_mutex_lock(&st->mu);
        if (st->alpn) {
            free(st->alpn->wire);
            free(st->alpn);
        }
        st->alpn = l;
        SSL_CTX_set_alpn_select_cb(ctx, sl_alpn_select_cb, l);
        for (sl_sni_cert *sc = st->sni; sc; sc = sc->next)
            SSL_CTX_set_alpn_select_cb(sc->ctx, sl_alpn_select_cb, l);
        pthread_mutex_unlock(&st->mu);
    } else {
        SSL_CTX_set_alpn_select_cb(ctx, sl_alpn_select_cb, l);
    }
    sl_rt_preempt_enable();
    return sl_net_ok_bool(true);
}

/* The protocol actually negotiated on a connection, or "" if the peer
 * offered none or nothing overlapped. Callers branch on this to decide
 * whether to speak h2 or fall back to HTTP/1.1. */
SL_API const char *sl_net_tls_alpn(void *sslv) {
    SSL *ssl = (SSL *)sslv;
    if (!ssl) return sl_strdup("");
    const unsigned char *p = NULL;
    unsigned int plen = 0;
    sl_rt_preempt_disable();
    SSL_get0_alpn_selected(ssl, &p, &plen);
    sl_rt_preempt_enable();
    if (!p || plen == 0) return sl_strdup("");
    char tmp[256];
    if (plen > sizeof(tmp) - 1) plen = sizeof(tmp) - 1;
    memcpy(tmp, p, plen);
    tmp[plen] = '\0';
    return sl_strdup(tmp);
}

/* The peer's certificate chain as concatenated DER, leaf first, in a
 * malloc'd buffer (NULL and 0 when it sent none). On a server this is
 * the client's identity in mTLS: with net.tls_ctx_require_client the
 * handshake has already verified it; without, it is whatever the client
 * chose to send. Callers hold the preempt bracket. */
static unsigned char *sl_tls_peer_der(SSL *ssl, size_t *out_len) {
    unsigned char *buf = NULL;
    size_t len = 0, cap = 0;
    STACK_OF(X509) *chain = SSL_get_peer_cert_chain(ssl);
    /* A client's chain starts with the leaf; a server's leaves it out
     * (OpenSSL's documented asymmetry), so the server adds it. */
    X509 *leaf = SSL_is_server(ssl) ? SSL_get1_peer_certificate(ssl) : NULL;
    int n = chain ? sk_X509_num(chain) : 0;
    for (int i = -1; i < n; i++) {
        X509 *x = i < 0 ? leaf : sk_X509_value(chain, i);
        int dl = x ? i2d_X509(x, NULL) : 0;
        if (dl <= 0)
            continue;
        if (len + (size_t)dl > cap) {
            size_t nc = cap ? cap * 2 : 4096;
            while (nc < len + (size_t)dl)
                nc *= 2;
            unsigned char *nb = (unsigned char *)realloc(buf, nc);
            if (!nb)
                break;
            buf = nb;
            cap = nc;
        }
        unsigned char *p = buf + len;
        if (i2d_X509(x, &p) == dl)
            len += (size_t)dl;
    }
    X509_free(leaf);
    ERR_clear_error();
    *out_len = len;
    return buf;
}

static sl_bytes *sl_tls_peer_bytes(unsigned char *buf, size_t len) {
    sl_bytes *b = sl_bytes_new(buf, (long long)len);
    sl_rt_preempt_disable();
    free(buf);
    sl_rt_preempt_enable();
    return b;
}

SL_API sl_bytes *sl_net_tls_peer_certs(void *sslv) {
    if (!sslv)
        return sl_bytes_new(NULL, 0);
    sl_rt_need_fat_stack();
    size_t len = 0;
    sl_rt_preempt_disable();
    unsigned char *buf = sl_tls_peer_der((SSL *)sslv, &len);
    sl_rt_preempt_enable();
    return sl_tls_peer_bytes(buf, len);
}

/* ---- TLS on a `link` ------------------------------------------------
 *
 * `c.tls_accept(ctx, deadline)` runs the server handshake on a link the
 * program already accepted, in the connection's own task, and from then
 * on the link's send and recv go through the session. Everything built on
 * a link -- http.read_frame, http.write, a server's whole loop -- serves
 * TLS unchanged.
 *
 * After `split()` two links share one session: the reader and its writer
 * half, on different fds (sl_net.c says why). OpenSSL does not allow two
 * threads in one SSL at once, so every call on it holds `mu`, with
 * preemption off so the holder cannot be descheduled with the lock; the
 * waits for the socket happen with it released. The session's BIO keeps
 * the reader's fd, which is therefore closed only with the session, when
 * the last link sharing it is freed -- a writer still sending can never
 * reach a number the kernel has given to someone else. */

typedef struct sl_link_tls {
    SSL *ssl;
    int ssl_fd;
    pthread_mutex_t mu;
    int refs;
    int down; /* the reader is gone: the session says no more */
} sl_link_tls;

static void sl_link_tls_lock(sl_link_tls *t) {
    sl_rt_preempt_disable();
    pthread_mutex_lock(&t->mu);
}

static void sl_link_tls_unlock(sl_link_tls *t) {
    pthread_mutex_unlock(&t->mu);
    sl_rt_preempt_enable();
}

/* A fault's detail is never retained or released, so it must be static:
 * OpenSSL's reason strings are (its own tables). Taking one drains the
 * error queue -- thread-local, so this runs on the thread that failed,
 * under the lock -- and the next failure then reports its own reason. */
static sl_fault sl_link_tls_fault(int kind, const char *op,
                                  const char *detail) {
    sl_fault f = sl_fault_make(kind, detail);
    f.op = op;
    return f;
}

static const char *sl_link_tls_reason(void) {
    unsigned long e = ERR_get_error();
    const char *r = e ? ERR_reason_error_string(e) : NULL;
    ERR_clear_error();
    return r ? r : "handshake failed";
}

/* The fault for an SSL call that failed with `err` and is not merely
 * waiting for the socket. */
static sl_fault sl_link_tls_failure(int err, const char *op) {
    if (sl_tls_clean_eof(err))
        return sl_fault_op(SL_FAULT_CLOSED, 0, op);
    if (err == SSL_ERROR_SYSCALL && errno == ECONNRESET)
        return sl_fault_op(SL_FAULT_RESET, ECONNRESET, op);
    if (err == SSL_ERROR_SYSCALL && errno == EPIPE)
        return sl_fault_op(SL_FAULT_CLOSED, EPIPE, op);
    return sl_link_tls_fault(SL_FAULT_IO, op, sl_link_tls_reason());
}

static int sl_link_tls_waiting(int err) {
    return err == SSL_ERROR_WANT_READ || err == SSL_ERROR_WANT_WRITE;
}

/* Waits on this link's own fd for what OpenSSL asked for. 0 to retry,
 * else the fault. */
static int sl_link_tls_park(sl_link *l, int err, int abort_on_shutdown,
                            sl_until u, const char *op, sl_fault *out) {
    int rw = err == SSL_ERROR_WANT_READ ? SL_REACTOR_READ : SL_REACTOR_WRITE;
    int w = sl_reactor_wait_until(l->fd, rw, abort_on_shutdown, u);
    if (w == 0)
        return 0;
    *out = sl_fault_op(w == -2 ? SL_FAULT_TIMEOUT : SL_FAULT_CLOSED, 0, op);
    return -1;
}

static sl_res_int_fault sl_link_tls_send(sl_link *l, const unsigned char *ptr,
                                         long long len, sl_until u) {
    sl_rt_need_fat_stack();
    sl_link_tls *t = (sl_link_tls *)l->tls;
    long long off = 0;
    while (off < len) {
        if (u && sl_until_hit(u))
            return sl_link_err_int(sl_fault_op(SL_FAULT_TIMEOUT, 0, "send"));
        long long chunk = len - off;
        if (chunk > 1 << 30)
            chunk = 1 << 30;
        sl_link_tls_lock(t);
        if (t->down) {
            sl_link_tls_unlock(t);
            return sl_link_err_int(sl_fault_op(SL_FAULT_CLOSED, 0, "send"));
        }
        ERR_clear_error();
        int n = SSL_write(t->ssl, ptr + off, (int)chunk);
        if (n > 0) {
            sl_link_tls_unlock(t);
            off += n;
            continue;
        }
        int err = SSL_get_error(t->ssl, n);
        if (!sl_link_tls_waiting(err)) {
            sl_fault f = sl_link_tls_failure(err, "send");
            sl_link_tls_unlock(t);
            return sl_link_err_int(f);
        }
        sl_link_tls_unlock(t);
        sl_fault f;
        if (sl_link_tls_park(l, err, 0, u, "send", &f) != 0)
            return sl_link_err_int(f);
    }
    return sl_link_ok_int(len);
}

/* Decrypted bytes OpenSSL already holds are returned before anything
 * waits on the socket: a record can carry more than one read's worth,
 * and the socket is not readable for the rest of it. End of stream --
 * close_notify, or a peer that just hung up, which browsers do -- is a
 * zero-byte read, as it is on a plain link. */
static sl_res_int_fault sl_link_tls_recv(sl_link *l, sl_wire w, sl_until u) {
    sl_rt_need_fat_stack();
    sl_link_tls *t = (sl_link_tls *)l->tls;
    int max = w.len > (1 << 30) ? (1 << 30) : (int)w.len;
    for (;;) {
        if (u && sl_until_hit(u))
            return sl_link_err_int(sl_fault_op(SL_FAULT_TIMEOUT, 0, "recv"));
        sl_link_tls_lock(t);
        ERR_clear_error();
        int n = SSL_read(t->ssl, w.ptr, max);
        if (n > 0) {
            sl_link_tls_unlock(t);
            return sl_link_ok_int((long long)n);
        }
        int err = SSL_get_error(t->ssl, n);
        if (sl_tls_clean_eof(err)) {
            sl_link_tls_unlock(t);
            return sl_link_ok_int(0);
        }
        if (!sl_link_tls_waiting(err)) {
            sl_fault f = sl_link_tls_failure(err, "recv");
            sl_link_tls_unlock(t);
            return sl_link_err_int(f);
        }
        sl_link_tls_unlock(t);
        sl_fault f;
        if (sl_link_tls_park(l, err, 1, u, "recv", &f) != 0)
            return sl_link_err_int(f);
    }
}

static void sl_link_tls_share(sl_link *l, sl_link *w) {
    sl_link_tls *t = (sl_link_tls *)l->tls;
    sl_link_tls_lock(t);
    t->refs++;
    sl_link_tls_unlock(t);
    w->tls = t;
}

/* The reader (or a link never split) ends the session: close_notify, best
 * effort since the socket is non-blocking, then, if a writer half shares
 * it, shutdown() so that writer's sends fail at once instead of queueing
 * behind a peer that will never read them. The last link out frees it. */
/* link.peer_certs() on a link carrying TLS: the session is shared with
 * a split writer, so its lock is held. */
static sl_bytes *sl_link_tls_peer_certs(sl_link *l) {
    sl_rt_need_fat_stack();
    sl_link_tls *t = (sl_link_tls *)l->tls;
    size_t len = 0;
    sl_link_tls_lock(t);
    unsigned char *buf = sl_tls_peer_der(t->ssl, &len);
    sl_link_tls_unlock(t);
    return sl_tls_peer_bytes(buf, len);
}

static void sl_link_tls_free(sl_link *l) {
    sl_rt_need_fat_stack();
    sl_link_tls *t = (sl_link_tls *)l->tls;
    sl_link_tls_lock(t);
    if (l->role != SL_LINK_WRITER && !t->down) {
        SSL_shutdown(t->ssl);
        ERR_clear_error();
        t->down = 1;
        if (l->role == SL_LINK_READER)
            shutdown(t->ssl_fd, SHUT_RDWR);
    }
    int last = --t->refs == 0;
    sl_link_tls_unlock(t);
    if (l->fd != t->ssl_fd) {
        sl_reactor_forget(l->fd);
        close(l->fd);
    }
    if (!last)
        return;
    sl_rt_preempt_disable();
    SSL_free(t->ssl);
    sl_reactor_forget(t->ssl_fd);
    close(t->ssl_fd);
    pthread_mutex_destroy(&t->mu);
    free(t);
    sl_rt_preempt_enable();
}

SL_API sl_res_int_fault sl_link_tls_accept(sl_link *l, void *ctxv,
                                           sl_until u) {
    sl_rt_need_fat_stack();
    if (!l || !l->live)
        return sl_link_err_int(sl_fault_op(SL_FAULT_CLOSED, 0, "tls"));
    if (l->tls)
        return sl_link_err_int(sl_link_tls_fault(SL_FAULT_IO, "tls",
                                                 "already started on this link"));
    if (l->role != SL_LINK_WHOLE)
        return sl_link_err_int(sl_link_tls_fault(SL_FAULT_IO, "tls",
                                                 "start TLS before splitting the link"));
    if (!ctxv)
        return sl_link_err_int(sl_link_tls_fault(SL_FAULT_IO, "tls",
                                                 "no TLS context"));
    sl_link_tls_send_fn = sl_link_tls_send;
    sl_link_tls_recv_fn = sl_link_tls_recv;
    sl_link_tls_share_fn = sl_link_tls_share;
    sl_link_tls_free_fn = sl_link_tls_free;
    sl_link_tls_peer_certs_fn = sl_link_tls_peer_certs;
    sl_rt_preempt_disable();
    ERR_clear_error();
    SSL *ssl = sl_tls_ssl_new_locked((SSL_CTX *)ctxv);
    const char *why = ssl ? NULL : sl_link_tls_reason();
    sl_rt_preempt_enable();
    if (!ssl)
        return sl_link_err_int(sl_link_tls_fault(SL_FAULT_IO, "tls", why));
    SSL_set_fd(ssl, l->fd);
    SSL_set_mode(ssl, SSL_MODE_ENABLE_PARTIAL_WRITE);
    for (;;) {
        sl_rt_preempt_disable();
        ERR_clear_error();
        int n = SSL_accept(ssl);
        int err = n == 1 ? SSL_ERROR_NONE : SSL_get_error(ssl, n);
        sl_fault f;
        int failed = 0;
        if (n != 1 && !sl_link_tls_waiting(err)) {
            f = sl_link_tls_failure(err, "tls");
            failed = 1;
        }
        sl_rt_preempt_enable();
        if (n == 1)
            break;
        if (!failed && sl_link_tls_park(l, err, 1, u, "tls", &f) == 0)
            continue;
        sl_rt_preempt_disable();
        SSL_free(ssl);
        sl_rt_preempt_enable();
        return sl_link_err_int(f);
    }
    if (SSL_get_verify_mode(ssl) & SSL_VERIFY_PEER) {
        X509 *peer = SSL_get_peer_certificate(ssl);
        const char *bad = NULL;
        if (!peer)
            bad = "client certificate required";
        else if (SSL_get_verify_result(ssl) != X509_V_OK)
            bad = X509_verify_cert_error_string(SSL_get_verify_result(ssl));
        if (peer)
            X509_free(peer);
        if (bad) {
            sl_rt_preempt_disable();
            SSL_free(ssl);
            sl_rt_preempt_enable();
            return sl_link_err_int(sl_link_tls_fault(SL_FAULT_IO, "tls", bad));
        }
    }
    sl_rt_preempt_disable();
    sl_link_tls *t = (sl_link_tls *)malloc(sizeof(sl_link_tls));
    if (t)
        pthread_mutex_init(&t->mu, NULL);
    sl_rt_preempt_enable();
    if (!t) {
        sl_rt_preempt_disable();
        SSL_free(ssl);
        sl_rt_preempt_enable();
        return sl_link_err_int(sl_link_tls_fault(SL_FAULT_IO, "tls",
                                                 "out of memory"));
    }
    t->ssl = ssl;
    t->ssl_fd = l->fd;
    t->refs = 1;
    t->down = 0;
    l->tls = t;
    return sl_link_ok_int(0);
}

/* ---- Production TLS hardening APIs ---------------------------------- */

static int sl_tls_parse_version(const char *ver, int allow_empty) {
    if (!ver || !ver[0]) return allow_empty ? 0 : -1;
    if (strcmp(ver, "1.2") == 0 || strcasecmp(ver, "TLS1.2") == 0 ||
        strcasecmp(ver, "TLSv1.2") == 0)
        return TLS1_2_VERSION;
    if (strcmp(ver, "1.3") == 0 || strcasecmp(ver, "TLS1.3") == 0 ||
        strcasecmp(ver, "TLSv1.3") == 0)
        return TLS1_3_VERSION;
    return -1;
}

/* Enable or disable TLS session resumption (server cache/tickets or client
 * per-host session cache). Refuses enabling on mTLS server contexts so peer
 * certificate verification is never weakened. */
SL_API sl_res_bool_str *sl_net_tls_ctx_session_cache(void *ctxv, int enabled) {
    sl_rt_need_fat_stack();
    SSL_CTX *ctx = (SSL_CTX *)ctxv;
    if (!ctx) return sl_net_err_bool("nil TLS context");
    char why[256];
    int ok = 1;
    sl_rt_preempt_disable();
    sl_tls_ctx_state *st = sl_tls_ctx_get_state(ctx);
    if (!st) {
        snprintf(why, sizeof(why), "out of memory");
        ok = 0;
    } else {
        pthread_mutex_lock(&st->mu);
        if (st->is_server) {
            if (enabled) {
                if (st->mtls || (SSL_CTX_get_verify_mode(ctx) & SSL_VERIFY_PEER)) {
                    snprintf(why, sizeof(why),
                             "cannot enable session resumption on mTLS context");
                    ok = 0;
                } else {
                    SSL_CTX_set_session_cache_mode(ctx, SSL_SESS_CACHE_SERVER);
                    SSL_CTX_clear_options(ctx, SSL_OP_NO_TICKET);
                    SSL_CTX_set_num_tickets(ctx, 2);
                    for (sl_sni_cert *sc = st->sni; sc; sc = sc->next) {
                        SSL_CTX_set_session_cache_mode(sc->ctx, SSL_SESS_CACHE_SERVER);
                        SSL_CTX_clear_options(sc->ctx, SSL_OP_NO_TICKET);
                        SSL_CTX_set_num_tickets(sc->ctx, 2);
                    }
                }
            } else {
                SSL_CTX_set_session_cache_mode(ctx, SSL_SESS_CACHE_OFF);
                SSL_CTX_set_options(ctx, SSL_OP_NO_TICKET);
                SSL_CTX_set_num_tickets(ctx, 0);
                for (sl_sni_cert *sc = st->sni; sc; sc = sc->next) {
                    SSL_CTX_set_session_cache_mode(sc->ctx, SSL_SESS_CACHE_OFF);
                    SSL_CTX_set_options(sc->ctx, SSL_OP_NO_TICKET);
                    SSL_CTX_set_num_tickets(sc->ctx, 0);
                }
            }
        } else {
            if (enabled) {
                st->client_sess_cache = 1;
                SSL_CTX_set_session_cache_mode(
                    ctx, SSL_SESS_CACHE_CLIENT | SSL_SESS_CACHE_NO_INTERNAL_STORE);
                SSL_CTX_sess_set_new_cb(ctx, sl_tls_new_session_cb);
            } else {
                st->client_sess_cache = 0;
                SSL_CTX_set_session_cache_mode(ctx, SSL_SESS_CACHE_OFF);
                SSL_CTX_sess_set_new_cb(ctx, NULL);
                sl_tls_client_sess *cs = st->client_sessions;
                st->client_sessions = NULL;
                st->client_sess_count = 0;
                while (cs) {
                    sl_tls_client_sess *nxt = cs->next;
                    free(cs->host);
                    SSL_SESSION_free(cs->sess);
                    free(cs);
                    cs = nxt;
                }
            }
        }
        pthread_mutex_unlock(&st->mu);
    }
    sl_rt_preempt_enable();
    if (!ok) return sl_net_err_bool(why);
    return sl_net_ok_bool(true);
}

SL_API bool sl_net_tls_reused(void *sslv) {
    SSL *ssl = (SSL *)sslv;
    if (!ssl) return false;
    sl_rt_preempt_disable();
    long r = SSL_session_reused(ssl);
    sl_rt_preempt_enable();
    return r != 0;
}

SL_API const char *sl_net_tls_version(void *sslv) {
    SSL *ssl = (SSL *)sslv;
    if (!ssl) return sl_strdup("");
    sl_rt_preempt_disable();
    const char *v = SSL_get_version(ssl);
    sl_rt_preempt_enable();
    return sl_strdup(v ? v : "");
}

SL_API const char *sl_net_tls_cipher(void *sslv) {
    SSL *ssl = (SSL *)sslv;
    if (!ssl) return sl_strdup("");
    sl_rt_preempt_disable();
    const char *c = SSL_get_cipher_name(ssl);
    sl_rt_preempt_enable();
    return sl_strdup(c ? c : "");
}

SL_API sl_res_bool_str *sl_net_tls_ctx_min_version(void *ctxv,
                                                   const char *ver) {
    sl_rt_need_fat_stack();
    SSL_CTX *ctx = (SSL_CTX *)ctxv;
    if (!ctx) return sl_net_err_bool("nil TLS context");
    int v = sl_tls_parse_version(ver, 0);
    if (v < 0)
        return sl_net_err_bool("unsupported min TLS version (use \"1.2\" or \"1.3\")");
    char why[256];
    int ok = 1;
    sl_rt_preempt_disable();
    sl_tls_ctx_state *st = sl_tls_ctx_get_state(ctx);
    if (st) pthread_mutex_lock(&st->mu);
    if (st && st->max_proto > 0 && v > st->max_proto) {
        snprintf(why, sizeof(why), "min TLS version exceeds max TLS version");
        ok = 0;
    } else if (SSL_CTX_set_min_proto_version(ctx, v) != 1) {
        sl_tls_err_into(why, sizeof(why));
        ok = 0;
    } else if (st) {
        st->min_proto = v;
        for (sl_sni_cert *sc = st->sni; sc; sc = sc->next)
            SSL_CTX_set_min_proto_version(sc->ctx, v);
    }
    if (st) pthread_mutex_unlock(&st->mu);
    sl_rt_preempt_enable();
    if (!ok) return sl_net_err_bool(why);
    return sl_net_ok_bool(true);
}

SL_API sl_res_bool_str *sl_net_tls_ctx_max_version(void *ctxv,
                                                   const char *ver) {
    sl_rt_need_fat_stack();
    SSL_CTX *ctx = (SSL_CTX *)ctxv;
    if (!ctx) return sl_net_err_bool("nil TLS context");
    int v = sl_tls_parse_version(ver, 1);
    if (v < 0)
        return sl_net_err_bool("unsupported max TLS version (use \"1.2\", \"1.3\", or \"\")");
    char why[256];
    int ok = 1;
    sl_rt_preempt_disable();
    sl_tls_ctx_state *st = sl_tls_ctx_get_state(ctx);
    if (st) pthread_mutex_lock(&st->mu);
    if (v > 0 && st && st->min_proto > 0 && v < st->min_proto) {
        snprintf(why, sizeof(why), "max TLS version is below min TLS version");
        ok = 0;
    } else if (SSL_CTX_set_max_proto_version(ctx, v) != 1) {
        sl_tls_err_into(why, sizeof(why));
        ok = 0;
    } else if (st) {
        st->max_proto = v;
        for (sl_sni_cert *sc = st->sni; sc; sc = sc->next)
            SSL_CTX_set_max_proto_version(sc->ctx, v);
    }
    if (st) pthread_mutex_unlock(&st->mu);
    sl_rt_preempt_enable();
    if (!ok) return sl_net_err_bool(why);
    return sl_net_ok_bool(true);
}

SL_API sl_res_bool_str *sl_net_tls_ctx_ciphers(void *ctxv,
                                               const char *tls12_list,
                                               const char *tls13_suites) {
    sl_rt_need_fat_stack();
    SSL_CTX *ctx = (SSL_CTX *)ctxv;
    if (!ctx) return sl_net_err_bool("nil TLS context");
    if ((!tls12_list || !tls12_list[0]) && (!tls13_suites || !tls13_suites[0]))
        return sl_net_err_bool("empty cipher specification");
    char why[256];
    int ok = 1;
    sl_rt_preempt_disable();
    sl_tls_ctx_state *st = sl_tls_ctx_get_state(ctx);
    if (st) pthread_mutex_lock(&st->mu);
    if (tls12_list && tls12_list[0]) {
        if (SSL_CTX_set_cipher_list(ctx, tls12_list) != 1) {
            sl_tls_err_into(why, sizeof(why));
            ok = 0;
        }
    }
    if (ok && tls13_suites && tls13_suites[0]) {
        if (SSL_CTX_set_ciphersuites(ctx, tls13_suites) != 1) {
            sl_tls_err_into(why, sizeof(why));
            ok = 0;
        }
    }
    if (ok) {
        SSL_CTX_set_options(ctx, SSL_OP_CIPHER_SERVER_PREFERENCE);
        if (st) {
            if (tls12_list && tls12_list[0]) {
                free(st->tls12_ciphers);
                st->tls12_ciphers = strdup(tls12_list);
            }
            if (tls13_suites && tls13_suites[0]) {
                free(st->tls13_ciphers);
                st->tls13_ciphers = strdup(tls13_suites);
            }
            for (sl_sni_cert *sc = st->sni; sc; sc = sc->next) {
                if (tls12_list && tls12_list[0])
                    SSL_CTX_set_cipher_list(sc->ctx, tls12_list);
                if (tls13_suites && tls13_suites[0])
                    SSL_CTX_set_ciphersuites(sc->ctx, tls13_suites);
                SSL_CTX_set_options(sc->ctx, SSL_OP_CIPHER_SERVER_PREFERENCE);
            }
        }
    }
    if (st) pthread_mutex_unlock(&st->mu);
    sl_rt_preempt_enable();
    if (!ok) return sl_net_err_bool(why);
    return sl_net_ok_bool(true);
}

/* Server-side OCSP stapling (RFC 6066): set or clear the DER OCSP response
 * stapled during handshakes when clients send status_request. */
SL_API sl_res_bool_str *sl_net_tls_ctx_set_ocsp_staple(void *ctxv,
                                                       sl_bytes *der) {
    sl_rt_need_fat_stack();
    SSL_CTX *ctx = (SSL_CTX *)ctxv;
    if (!ctx) return sl_net_err_bool("nil TLS context");
    size_t dlen = (der && der->len > 0) ? (size_t)der->len : 0;
    if (dlen > 1048576)
        return sl_net_err_bool("OCSP staple exceeds 1 MiB limit");
    int ok = 1;
    sl_rt_preempt_disable();
    sl_tls_ctx_state *st = sl_tls_ctx_get_state(ctx);
    if (!st) {
        ok = 0;
    } else {
        unsigned char *copy = NULL;
        if (dlen > 0) {
            copy = (unsigned char *)malloc(dlen);
            if (!copy) ok = 0;
            else memcpy(copy, der->ptr, dlen);
        }
        if (ok) {
            pthread_mutex_lock(&st->mu);
            free(st->ocsp_der);
            st->ocsp_der = copy;
            st->ocsp_len = dlen;
            if (dlen > 0)
                SSL_CTX_set_tlsext_status_cb(ctx, sl_tls_ocsp_cb);
            else
                SSL_CTX_set_tlsext_status_cb(ctx, NULL);
            for (sl_sni_cert *sc = st->sni; sc; sc = sc->next) {
                sl_tls_ctx_state *lst = sl_tls_ctx_get_state(sc->ctx);
                if (lst) {
                    unsigned char *lcopy = NULL;
                    if (dlen > 0) {
                        lcopy = (unsigned char *)malloc(dlen);
                        if (lcopy) memcpy(lcopy, der->ptr, dlen);
                    }
                    pthread_mutex_lock(&lst->mu);
                    free(lst->ocsp_der);
                    lst->ocsp_der = lcopy;
                    lst->ocsp_len = lcopy ? dlen : 0;
                    if (lcopy)
                        SSL_CTX_set_tlsext_status_cb(sc->ctx, sl_tls_ocsp_cb);
                    else
                        SSL_CTX_set_tlsext_status_cb(sc->ctx, NULL);
                    pthread_mutex_unlock(&lst->mu);
                }
            }
            pthread_mutex_unlock(&st->mu);
        }
    }
    sl_rt_preempt_enable();
    if (!ok) return sl_net_err_bool("out of memory");
    return sl_net_ok_bool(true);
}

/* Client-side OCSP stapling request toggle. */
SL_API sl_res_bool_str *sl_net_tls_ctx_request_ocsp(void *ctxv, int enabled) {
    sl_rt_need_fat_stack();
    SSL_CTX *ctx = (SSL_CTX *)ctxv;
    if (!ctx) return sl_net_err_bool("nil TLS context");
    int ok = 1;
    sl_rt_preempt_disable();
    sl_tls_ctx_state *st = sl_tls_ctx_get_state(ctx);
    if (!st) {
        ok = 0;
    } else {
        pthread_mutex_lock(&st->mu);
        st->client_request_ocsp = enabled ? 1 : 0;
        pthread_mutex_unlock(&st->mu);
    }
    sl_rt_preempt_enable();
    if (!ok) return sl_net_err_bool("out of memory");
    return sl_net_ok_bool(true);
}

/* Stapled DER OCSP response received on a client TLS connection, or empty. */
SL_API sl_bytes *sl_net_tls_ocsp_response(void *sslv) {
    SSL *ssl = (SSL *)sslv;
    if (!ssl) return sl_bytes_new(NULL, 0);
    sl_rt_need_fat_stack();
    unsigned char *copy = NULL;
    long len = 0;
    sl_rt_preempt_disable();
    const unsigned char *p = NULL;
    len = SSL_get_tlsext_status_ocsp_resp(ssl, &p);
    if (p && len > 0) {
        copy = (unsigned char *)malloc((size_t)len);
        if (copy) memcpy(copy, p, (size_t)len);
    }
#ifdef SSL_CTRL_GET_TLSEXT_STATUS_REQ_OCSP_RESP_EX
    if (!copy) {
        STACK_OF(OCSP_RESPONSE) *sk = NULL;
        if (SSL_get0_tlsext_status_ocsp_resp_ex(ssl, &sk) > 0 && sk &&
            sk_OCSP_RESPONSE_num(sk) > 0) {
            OCSP_RESPONSE *resp = sk_OCSP_RESPONSE_value(sk, 0);
            if (resp) {
                int dlen = i2d_OCSP_RESPONSE(resp, NULL);
                if (dlen > 0) {
                    copy = (unsigned char *)malloc((size_t)dlen);
                    if (copy) {
                        unsigned char *out = copy;
                        if (i2d_OCSP_RESPONSE(resp, &out) == dlen) {
                            len = dlen;
                        } else {
                            free(copy);
                            copy = NULL;
                            len = 0;
                        }
                    }
                }
            }
        }
    }
#endif
    sl_rt_preempt_enable();
    if (!copy || len <= 0) return sl_bytes_new(NULL, 0);
    return sl_tls_peer_bytes(copy, (size_t)len);
}
