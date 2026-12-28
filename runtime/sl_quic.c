/* QUIC transport over OpenSSL 3.5+ (RFC 9000/9001/9002).
 *
 * Linked only when a program references net.quic_* (shares OpenSSL link flags
 * via want_tls; zero new system dependencies). On OpenSSL < 3.5 (e.g. Ubuntu
 * 24.04's 3.0.13), every entry point compiles cleanly and returns a clear
 * runtime error explaining that OpenSSL 3.5+ is required.
 */

#ifndef SL_QUIC_H
#include "sl_quic.h"
#endif

#include <openssl/ssl.h>
#include <openssl/err.h>
#include <openssl/bio.h>
#include <openssl/x509v3.h>

#if defined(OPENSSL_VERSION_NUMBER) && OPENSSL_VERSION_NUMBER >= 0x30500000L && !defined(OPENSSL_NO_QUIC)
#define SL_HAVE_QUIC 1
#include <openssl/quic.h>
#else
#define SL_HAVE_QUIC 0
#endif

#if SL_HAVE_QUIC

/* One UDP socket and what shares it: a dialled connection and its streams,
 * or a listener, the connections it accepted and theirs.
 *
 * OpenSSL takes in every datagram for whichever object is used, so the
 * socket's readiness says nothing to the task whose data another task's call
 * already took. So of the tasks waiting, one waits on the socket (the
 * poller) and the rest are parked here, and whoever takes in a datagram
 * wakes them all to look again (sl_quic_wake). They used to wait on the
 * socket each, where the reactor keeps one task for each direction, and
 * look again every 2 ms; but the first to wait saw no others, did not, and
 * slept until its deadline if a second took its data. */
typedef struct sl_quic_domain {
    int fd;
    pthread_mutex_t mu;
    int refcnt;
    sl_task *parked;    /* by `next`, each with its io_deadline_ns */
    int polling;        /* a task is the poller, */
    int poll_rw;        /* waiting in this direction, */
    sl_until poll_until; /* until then (0: for ever), */
    int interrupted;    /* and has been told to stop */
    unsigned wakes;     /* counts sl_quic_wake */
    int took;           /* datagrams came in since the last one */
} sl_quic_domain;

typedef struct sl_quic_obj {
    SSL *ssl;
    sl_quic_domain *dom;
    int closed;
} sl_quic_obj;

static sl_quic_domain *sl_quic_domain_new(int fd) {
    sl_quic_domain *d = (sl_quic_domain *)calloc(1, sizeof(*d));
    if (!d) return NULL;
    d->fd = fd;
    pthread_mutex_init(&d->mu, NULL);
    d->refcnt = 1;
    return d;
}

static void sl_quic_domain_unref(sl_quic_domain *d) {
    if (!d) return;
    int destroy = 0;
    sl_rt_preempt_disable();
    pthread_mutex_lock(&d->mu);
    d->refcnt--;
    if (d->refcnt <= 0) destroy = 1;
    pthread_mutex_unlock(&d->mu);
    sl_rt_preempt_enable();
    if (destroy) {
        pthread_mutex_destroy(&d->mu);
        free(d);
    }
}

static void sl_quic_lock(sl_quic_domain *d) {
    sl_rt_preempt_disable();
    pthread_mutex_lock(&d->mu);
}

/* The socket's BIO calls this around each operation: see `took`. */
static long sl_quic_bio_cb(BIO *b, int oper, const char *argp, size_t len,
                           int argi, long argl, int ret, size_t *processed) {
    (void)argp; (void)len; (void)argi; (void)argl;
    if (oper == (BIO_CB_RECVMMSG | BIO_CB_RETURN) && ret > 0 && processed &&
        *processed > 0)
        ((sl_quic_domain *)BIO_get_callback_arg(b))->took = 1;
    return ret;
}

static void sl_quic_watch(sl_quic_domain *d, BIO *bio) {
    BIO_set_callback_arg(bio, (char *)d);
    BIO_set_callback_ex(bio, sl_quic_bio_cb);
}

/* Under the domain's lock, as is everything down to sl_quic_wait. */
static void sl_quic_interrupt_poller(sl_quic_domain *d) {
    if (d->polling && !d->interrupted) {
        d->interrupted = 1;
        sl_reactor_interrupt(d->fd, d->poll_rw);
    }
}

/* Every waiting task looks again. */
static void sl_quic_wake(sl_quic_domain *d) {
    d->took = 0;
    d->wakes++;
    sl_task *t = d->parked;
    d->parked = NULL;
    while (t) {
        sl_task *next = t->next;
        t->next = NULL;
        sl_task_resume(t);
        t = next;
    }
    sl_quic_interrupt_poller(d);
}

static void sl_quic_unlock(sl_quic_domain *d) {
    if (d->took)
        sl_quic_wake(d);
    pthread_mutex_unlock(&d->mu);
    sl_rt_preempt_enable();
}

/* When OpenSSL next has something to do for anything on the socket (resend
 * a lost packet, give up on a peer), or 0. */
static sl_until sl_quic_event_at(SSL *ssl) {
    struct timeval tv;
    int is_inf = 1;
    if (SSL_get_event_timeout(ssl, &tv, &is_inf) != 1 || is_inf)
        return 0;
    long long ns = (long long)tv.tv_sec * 1000000000LL +
                   (long long)tv.tv_usec * 1000LL;
    if (ns < 100000LL) ns = 100000LL; /* 100 us floor to avoid busy spin */
    return (sl_until)(sl_now_ns() + ns);
}

static sl_until sl_quic_sooner(sl_until a, sl_until b) {
    return !a || (b && b < a) ? b : a;
}

/* The poller sleeps until `at` at the latest: it looks again if it was
 * going to sleep longer. */
static void sl_quic_poll_by(sl_quic_domain *d, sl_until at) {
    if (at && (!d->poll_until || at < d->poll_until))
        sl_quic_interrupt_poller(d);
}

/* sl_quic_unlock after sending: the poller must be up to send it again if
 * it is lost, as this task may not wait at all. */
static void sl_quic_unlock_sent(sl_quic_domain *d, SSL *ssl) {
    if (d->polling && !d->took)
        sl_quic_poll_by(d, sl_quic_event_at(ssl));
    sl_quic_unlock(d);
}

/* sl_quic_unlock before waiting: what sl_quic_wait compares, so that a
 * datagram another task takes in between is not missed. */
static unsigned sl_quic_unlock_seen(sl_quic_domain *d) {
    if (d->took)
        sl_quic_wake(d);
    unsigned seen = d->wakes;
    sl_quic_unlock(d);
    return seen;
}

/* Until something may have changed for `ssl` since `seen`: 0, to try again;
 * -2 at the caller's deadline; -1 or SL_REACTOR_CLOSED. */
static int sl_quic_wait(SSL *ssl, sl_quic_domain *dom, unsigned seen,
                        sl_until user_deadline) {
    if (user_deadline && sl_until_hit(user_deadline))
        return -2;
    int w = 0;
    sl_quic_lock(dom);
    if (dom->wakes == seen && dom->polling) {
        sl_task *self = sl_rt_cur();
        self->io_deadline_ns = user_deadline;
        self->next = dom->parked;
        dom->parked = self;
        sl_quic_poll_by(dom, sl_quic_sooner(user_deadline,
                                            sl_quic_event_at(ssl)));
        sl_task_set_wait(self, "quic io");
        sl_task_park(&dom->mu);
        self->io_deadline_ns = 0;
        sl_rt_preempt_enable(); /* sl_quic_lock's; the park unlocked mu */
    } else if (dom->wakes == seen) {
        dom->polling = 1;
        do {
            sl_until dl = sl_quic_sooner(user_deadline, sl_quic_event_at(ssl));
            for (sl_task *t = dom->parked; t; t = t->next)
                dl = sl_quic_sooner(dl, t->io_deadline_ns);
            dom->poll_until = dl;
            /* Whatever is waited for, it comes in a datagram, unless
               OpenSSL has one to send that the socket had no room for. */
            dom->poll_rw = SSL_net_write_desired(ssl) ? SL_REACTOR_WRITE
                                                      : SL_REACTOR_READ;
            sl_quic_unlock(dom);

            w = sl_reactor_wait_until(dom->fd, dom->poll_rw, 1, dl);

            sl_quic_lock(dom);
            if (dom->interrupted) {
                sl_reactor_interrupt_clear(dom->fd, dom->poll_rw);
                dom->interrupted = 0;
                /* only to wait less long: still the poller */
                if (w == 0 && dom->wakes == seen)
                    continue;
            }
            break;
        } while (1);
        dom->polling = 0;
        /* Somebody else has to poll now, and may have what came in. */
        SSL_handle_events(ssl);
        ERR_clear_error();
        sl_quic_wake(dom);
        sl_quic_unlock(dom);
    } else {
        sl_quic_unlock(dom);
    }
    if (w == -1 || w == SL_REACTOR_CLOSED)
        return w;
    if (user_deadline && sl_until_hit(user_deadline))
        return -2;
    return 0;
}

static void sl_quic_err_into(char *buf, size_t n) {
    unsigned long e = ERR_get_error();
    if (e) {
        ERR_error_string_n(e, buf, n);
        ERR_clear_error();
    } else {
        snprintf(buf, n, "quic error");
    }
}

static int sl_quic_default_alpn_cb(SSL *ssl, const unsigned char **out,
                                   unsigned char *outlen,
                                   const unsigned char *in, unsigned int inlen,
                                   void *arg) {
    (void)ssl;
    (void)arg;
    static const unsigned char h3[] = {2, 'h', '3'};
    unsigned char *chosen = NULL;
    unsigned char chosen_len = 0;
    if (SSL_select_next_proto(&chosen, &chosen_len, h3, sizeof(h3), in, inlen)
            == OPENSSL_NPN_NEGOTIATED) {
        *out = chosen;
        *outlen = chosen_len;
        return SSL_TLSEXT_ERR_OK;
    }
    return SSL_TLSEXT_ERR_ALERT_FATAL;
}

SL_API sl_res_rawptr_str *sl_net_quic_client_ctx(const char *ca_path) {
    sl_rt_need_fat_stack();
    sl_rt_preempt_disable();
    SSL_CTX *ctx = SSL_CTX_new(OSSL_QUIC_client_method());
    if (!ctx) {
        char ebuf[256];
        sl_quic_err_into(ebuf, sizeof(ebuf));
        sl_rt_preempt_enable();
        return sl_net_err_rawptr(ebuf);
    }
    SSL_CTX_set_verify(ctx, SSL_VERIFY_PEER, NULL);
    if (ca_path && ca_path[0]) {
        if (!SSL_CTX_load_verify_locations(ctx, ca_path, NULL)) {
            char ebuf[256];
            sl_quic_err_into(ebuf, sizeof(ebuf));
            SSL_CTX_free(ctx);
            sl_rt_preempt_enable();
            return sl_net_err_rawptr(ebuf);
        }
    } else {
        SSL_CTX_set_default_verify_paths(ctx);
    }
    static const unsigned char h3[] = {2, 'h', '3'};
    SSL_CTX_set_alpn_protos(ctx, h3, sizeof(h3));
    sl_rt_preempt_enable();
    return sl_net_ok_rawptr((void *)ctx);
}

SL_API sl_res_rawptr_str *sl_net_quic_server_ctx(const char *cert_path,
                                                 const char *key_path) {
    sl_rt_need_fat_stack();
    sl_rt_preempt_disable();
    SSL_CTX *ctx = SSL_CTX_new(OSSL_QUIC_server_method());
    if (!ctx) {
        char ebuf[256];
        sl_quic_err_into(ebuf, sizeof(ebuf));
        sl_rt_preempt_enable();
        return sl_net_err_rawptr(ebuf);
    }
    if (!cert_path || !key_path ||
        SSL_CTX_use_certificate_chain_file(ctx, cert_path) != 1 ||
        SSL_CTX_use_PrivateKey_file(ctx, key_path, SSL_FILETYPE_PEM) != 1 ||
        SSL_CTX_check_private_key(ctx) != 1) {
        char ebuf[256];
        sl_quic_err_into(ebuf, sizeof(ebuf));
        SSL_CTX_free(ctx);
        sl_rt_preempt_enable();
        return sl_net_err_rawptr(ebuf);
    }
    SSL_CTX_set_alpn_select_cb(ctx, sl_quic_default_alpn_cb, NULL);
    sl_rt_preempt_enable();
    return sl_net_ok_rawptr((void *)ctx);
}

static int sl_quic_resolve_udp(const char *host, int port,
                               struct sockaddr_storage *out_sa,
                               socklen_t *out_len) {
    char pbuf[16];
    snprintf(pbuf, sizeof(pbuf), "%d", port);
    struct addrinfo hints, *res = NULL;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_DGRAM;
    int rc = getaddrinfo((host && host[0]) ? host : NULL, pbuf, &hints, &res);
    if (rc != 0 || !res) {
        if (res) freeaddrinfo(res);
        return -1;
    }
    memcpy(out_sa, res->ai_addr, (size_t)res->ai_addrlen);
    *out_len = res->ai_addrlen;
    freeaddrinfo(res);
    return 0;
}

static BIO_ADDR *sl_quic_bio_addr_from_sa(const struct sockaddr_storage *sa) {
    BIO_ADDR *ba = BIO_ADDR_new();
    if (!ba) return NULL;
    if (sa->ss_family == AF_INET) {
        const struct sockaddr_in *in = (const struct sockaddr_in *)sa;
        if (!BIO_ADDR_rawmake(ba, AF_INET, &in->sin_addr, sizeof(in->sin_addr),
                              in->sin_port)) {
            BIO_ADDR_free(ba);
            return NULL;
        }
    } else if (sa->ss_family == AF_INET6) {
        const struct sockaddr_in6 *in6 = (const struct sockaddr_in6 *)sa;
        if (!BIO_ADDR_rawmake(ba, AF_INET6, &in6->sin6_addr,
                              sizeof(in6->sin6_addr), in6->sin6_port)) {
            BIO_ADDR_free(ba);
            return NULL;
        }
    } else {
        BIO_ADDR_free(ba);
        return NULL;
    }
    return ba;
}

SL_API sl_res_rawptr_str *sl_net_quic_dial(const char *host, int port,
                                           void *ctxv, sl_until u) {
    sl_rt_need_fat_stack();
    if (!ctxv) return sl_net_err_rawptr("quic: null ctx");
    struct sockaddr_storage sa;
    socklen_t salen = 0;
    if (sl_quic_resolve_udp(host, port, &sa, &salen) < 0)
        return sl_net_err_rawptr("quic: resolve failed");

    int fd = socket(sa.ss_family, SOCK_DGRAM, 0);
    if (fd < 0) return sl_net_err_rawptr(strerror(errno));
    sl_net_set_nonblocking(fd);
    if (connect(fd, (struct sockaddr *)&sa, salen) < 0 && errno != EINPROGRESS) {
        int e = errno;
        close(fd);
        return sl_net_err_rawptr(strerror(e));
    }

    sl_rt_preempt_disable();
    SSL *ssl = SSL_new((SSL_CTX *)ctxv);
    if (!ssl) {
        char ebuf[256];
        sl_quic_err_into(ebuf, sizeof(ebuf));
        sl_rt_preempt_enable();
        close(fd);
        return sl_net_err_rawptr(ebuf);
    }
    BIO *bio = BIO_new_dgram(fd, BIO_CLOSE);
    if (!bio) {
        SSL_free(ssl);
        sl_rt_preempt_enable();
        close(fd);
        return sl_net_err_rawptr("quic: BIO_new_dgram failed");
    }
    BIO_ADDR *peer = sl_quic_bio_addr_from_sa(&sa);
    if (peer) {
        BIO_dgram_set_peer(bio, peer);
        SSL_set1_initial_peer_addr(ssl, peer);
        BIO_ADDR_free(peer);
    }
    SSL_set_bio(ssl, bio, bio);
    if (host && host[0]) {
        struct in_addr v4;
        struct in6_addr v6;
        int is_ip = (inet_pton(AF_INET, host, &v4) == 1) ||
                    (inet_pton(AF_INET6, host, &v6) == 1);
        X509_VERIFY_PARAM *vp = SSL_get0_param(ssl);
        if (is_ip) {
            if (vp) X509_VERIFY_PARAM_set1_ip_asc(vp, host);
        } else {
            SSL_set_tlsext_host_name(ssl, host);
            if (vp) X509_VERIFY_PARAM_set1_host(vp, host, strlen(host));
        }
    }
    SSL_set_default_stream_mode(ssl, SSL_DEFAULT_STREAM_MODE_NONE);
    SSL_set_incoming_stream_policy(ssl, SSL_INCOMING_STREAM_POLICY_ACCEPT, 0);
    SSL_set_blocking_mode(ssl, 0);
    sl_rt_preempt_enable();

    sl_quic_domain *dom = sl_quic_domain_new(fd);
    if (!dom) {
        sl_rt_preempt_disable();
        SSL_free(ssl);
        sl_rt_preempt_enable();
        return sl_net_err_rawptr("quic: out of memory");
    }
    sl_quic_watch(dom, bio);

    for (;;) {
        sl_quic_lock(dom);
        ERR_clear_error();
        int r = SSL_connect(ssl);
        int err = (r == 1) ? 0 : SSL_get_error(ssl, r);
        char ebuf[256];
        ebuf[0] = '\0';
        if (r != 1 && err != SSL_ERROR_WANT_READ && err != SSL_ERROR_WANT_WRITE)
            sl_quic_err_into(ebuf, sizeof(ebuf));
        unsigned seen = sl_quic_unlock_seen(dom);

        if (r == 1) break;
        if (err != SSL_ERROR_WANT_READ && err != SSL_ERROR_WANT_WRITE) {
            sl_rt_preempt_disable();
            SSL_free(ssl);
            sl_rt_preempt_enable();
            sl_quic_domain_unref(dom);
            return sl_net_err_rawptr(ebuf[0] ? ebuf : "quic handshake failed");
        }
        int w = sl_quic_wait(ssl, dom, seen, u);
        if (w == -2) {
            sl_rt_preempt_disable();
            SSL_free(ssl);
            sl_rt_preempt_enable();
            sl_quic_domain_unref(dom);
            return sl_net_err_rawptr("timeout");
        }
        if (w < 0) {
            sl_rt_preempt_disable();
            SSL_free(ssl);
            sl_rt_preempt_enable();
            sl_quic_domain_unref(dom);
            return sl_net_err_rawptr("interrupted");
        }
    }

    sl_quic_obj *obj = (sl_quic_obj *)calloc(1, sizeof(*obj));
    if (!obj) {
        sl_rt_preempt_disable();
        SSL_free(ssl);
        sl_rt_preempt_enable();
        sl_quic_domain_unref(dom);
        return sl_net_err_rawptr("quic: out of memory");
    }
    obj->ssl = ssl;
    obj->dom = dom;
    return sl_net_ok_rawptr((void *)obj);
}

SL_API sl_res_rawptr_str *sl_net_quic_listen(const char *host, int port,
                                             void *ctxv) {
    sl_rt_need_fat_stack();
    if (!ctxv) return sl_net_err_rawptr("quic: null ctx");
    struct sockaddr_storage sa;
    socklen_t salen = 0;
    if (sl_quic_resolve_udp(host, port, &sa, &salen) < 0)
        return sl_net_err_rawptr("quic: resolve failed");

    int fd = socket(sa.ss_family, SOCK_DGRAM, 0);
    if (fd < 0) return sl_net_err_rawptr(strerror(errno));
    int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    if (bind(fd, (struct sockaddr *)&sa, salen) < 0) {
        int e = errno;
        close(fd);
        return sl_net_err_rawptr(strerror(e));
    }
    sl_net_set_nonblocking(fd);

    sl_rt_preempt_disable();
    SSL *listener = SSL_new_listener((SSL_CTX *)ctxv, 0);
    if (!listener) {
        char ebuf[256];
        sl_quic_err_into(ebuf, sizeof(ebuf));
        sl_rt_preempt_enable();
        close(fd);
        return sl_net_err_rawptr(ebuf);
    }
    BIO *bio = BIO_new_dgram(fd, BIO_CLOSE);
    if (!bio) {
        SSL_free(listener);
        sl_rt_preempt_enable();
        close(fd);
        return sl_net_err_rawptr("quic: BIO_new_dgram failed");
    }
    SSL_set_bio(listener, bio, bio);
    SSL_set_blocking_mode(listener, 0);
    if (SSL_listen(listener) != 1) {
        char ebuf[256];
        sl_quic_err_into(ebuf, sizeof(ebuf));
        SSL_free(listener);
        sl_rt_preempt_enable();
        return sl_net_err_rawptr(ebuf);
    }
    sl_rt_preempt_enable();

    sl_quic_domain *dom = sl_quic_domain_new(fd);
    sl_quic_obj *obj = (sl_quic_obj *)calloc(1, sizeof(*obj));
    if (!dom || !obj) {
        free(obj);
        sl_rt_preempt_disable();
        SSL_free(listener);
        sl_rt_preempt_enable();
        sl_quic_domain_unref(dom);
        return sl_net_err_rawptr("quic: out of memory");
    }
    sl_quic_watch(dom, bio);
    obj->ssl = listener;
    obj->dom = dom;
    return sl_net_ok_rawptr((void *)obj);
}

SL_API long long sl_net_quic_listener_port(void *lv) {
    sl_quic_obj *l = (sl_quic_obj *)lv;
    if (!l || !l->dom) return 0;
    struct sockaddr_storage sa;
    socklen_t salen = sizeof(sa);
    if (getsockname(l->dom->fd, (struct sockaddr *)&sa, &salen) < 0)
        return 0;
    if (sa.ss_family == AF_INET)
        return (long long)ntohs(((struct sockaddr_in *)&sa)->sin_port);
    if (sa.ss_family == AF_INET6)
        return (long long)ntohs(((struct sockaddr_in6 *)&sa)->sin6_port);
    return 0;
}

SL_API sl_res_rawptr_str *sl_net_quic_accept(void *lv, sl_until u) {
    sl_rt_need_fat_stack();
    sl_quic_obj *l = (sl_quic_obj *)lv;
    if (!l || !l->ssl || l->closed)
        return sl_net_err_rawptr("quic: listener closed");

    for (;;) {
        sl_quic_lock(l->dom);
        ERR_clear_error();
        SSL_handle_events(l->ssl);
        SSL *conn = SSL_accept_connection(l->ssl, SSL_ACCEPT_CONNECTION_NO_BLOCK);
        if (conn) {
            SSL_set_default_stream_mode(conn, SSL_DEFAULT_STREAM_MODE_NONE);
            SSL_set_incoming_stream_policy(conn, SSL_INCOMING_STREAM_POLICY_ACCEPT, 0);
            SSL_set_blocking_mode(conn, 0);
            l->dom->refcnt++;
            sl_quic_unlock(l->dom);

            /* Drive server-side QUIC+TLS handshake to completion so ALPN and
             * peer state are ready when net.quic_accept returns. */
            for (;;) {
                sl_quic_lock(l->dom);
                ERR_clear_error();
                int hr = SSL_accept(conn);
                int herr = (hr == 1) ? 0 : SSL_get_error(conn, hr);
                char ebuf[256];
                ebuf[0] = '\0';
                if (hr != 1 && herr != SSL_ERROR_WANT_READ && herr != SSL_ERROR_WANT_WRITE)
                    sl_quic_err_into(ebuf, sizeof(ebuf));
                unsigned seen = sl_quic_unlock_seen(l->dom);

                if (hr == 1) break;
                if (herr != SSL_ERROR_WANT_READ && herr != SSL_ERROR_WANT_WRITE) {
                    sl_quic_lock(l->dom);
                    SSL_free(conn);
                    sl_quic_unlock(l->dom);
                    sl_quic_domain_unref(l->dom);
                    return sl_net_err_rawptr(ebuf[0] ? ebuf : "quic accept handshake failed");
                }
                int hw = sl_quic_wait(conn, l->dom, seen, u);
                if (hw == -2) {
                    sl_quic_lock(l->dom);
                    SSL_free(conn);
                    sl_quic_unlock(l->dom);
                    sl_quic_domain_unref(l->dom);
                    return sl_net_err_rawptr("timeout");
                }
                if (hw < 0) {
                    sl_quic_lock(l->dom);
                    SSL_free(conn);
                    sl_quic_unlock(l->dom);
                    sl_quic_domain_unref(l->dom);
                    return sl_net_err_rawptr("interrupted");
                }
            }

            sl_quic_obj *obj = (sl_quic_obj *)calloc(1, sizeof(*obj));
            if (!obj) {
                sl_quic_lock(l->dom);
                SSL_free(conn);
                sl_quic_unlock(l->dom);
                sl_quic_domain_unref(l->dom);
                return sl_net_err_rawptr("quic: out of memory");
            }
            obj->ssl = conn;
            obj->dom = l->dom;
            return sl_net_ok_rawptr((void *)obj);
        }
        unsigned seen = sl_quic_unlock_seen(l->dom);

        int w = sl_quic_wait(l->ssl, l->dom, seen, u);
        if (w == -2) return sl_net_err_rawptr("timeout");
        if (w < 0) return sl_net_err_rawptr("interrupted");
    }
}

SL_API void sl_net_quic_listener_close(void *lv) {
    sl_rt_need_fat_stack();
    sl_quic_obj *l = (sl_quic_obj *)lv;
    if (!l) return;
    sl_quic_domain *dom = l->dom;
    if (l->ssl && !l->closed) {
        l->closed = 1;
        sl_quic_lock(dom);
        SSL_free(l->ssl);
        l->ssl = NULL;
        sl_quic_wake(dom);
        sl_quic_unlock(dom);
    }
    free(l);
    sl_quic_domain_unref(dom);
}

SL_API const char *sl_net_quic_alpn(void *cv) {
    sl_rt_need_fat_stack();
    sl_quic_obj *c = (sl_quic_obj *)cv;
    if (!c || !c->ssl) return sl_strdup("");
    const unsigned char *data = NULL;
    unsigned int len = 0;
    sl_quic_lock(c->dom);
    SSL_get0_alpn_selected(c->ssl, &data, &len);
    char tmp[256];
    if (data && len > 0) {
        if (len > sizeof(tmp) - 1) len = sizeof(tmp) - 1;
        memcpy(tmp, data, len);
        tmp[len] = '\0';
    } else {
        tmp[0] = '\0';
    }
    sl_quic_unlock(c->dom);
    return sl_strdup(tmp);
}

SL_API void sl_net_quic_close(void *cv, long long err_code,
                              const char *reason) {
    sl_rt_need_fat_stack();
    sl_quic_obj *c = (sl_quic_obj *)cv;
    if (!c) return;
    sl_quic_domain *dom = c->dom;
    if (c->ssl && !c->closed) {
        c->closed = 1;
        SSL_SHUTDOWN_EX_ARGS args;
        memset(&args, 0, sizeof(args));
        args.quic_error_code = (uint64_t)err_code;
        args.quic_reason = reason ? reason : "";
        sl_quic_lock(dom);
        (void)SSL_shutdown_ex(c->ssl,
                              SSL_SHUTDOWN_FLAG_RAPID | SSL_SHUTDOWN_FLAG_NO_BLOCK,
                              &args, sizeof(args));
        SSL_handle_events(c->ssl);
        SSL_free(c->ssl);
        c->ssl = NULL;
        sl_quic_wake(dom); /* its streams have ended */
        sl_quic_unlock(dom);
    }
    free(c);
    sl_quic_domain_unref(dom);
}

SL_API sl_res_rawptr_str *sl_net_quic_open_stream(void *cv, int uni) {
    sl_rt_need_fat_stack();
    sl_quic_obj *c = (sl_quic_obj *)cv;
    if (!c || !c->ssl || c->closed)
        return sl_net_err_rawptr("quic: connection closed");
    uint64_t flags = uni ? SSL_STREAM_FLAG_UNI : 0;
    sl_quic_lock(c->dom);
    ERR_clear_error();
    SSL_handle_events(c->ssl);
    SSL *s = SSL_new_stream(c->ssl, flags);
    if (!s) {
        char ebuf[256];
        sl_quic_err_into(ebuf, sizeof(ebuf));
        sl_quic_unlock(c->dom);
        return sl_net_err_rawptr(ebuf);
    }
    SSL_set_blocking_mode(s, 0);
    c->dom->refcnt++;
    sl_quic_unlock(c->dom);

    sl_quic_obj *obj = (sl_quic_obj *)calloc(1, sizeof(*obj));
    if (!obj) {
        sl_quic_lock(c->dom);
        SSL_free(s);
        sl_quic_unlock(c->dom);
        sl_quic_domain_unref(c->dom);
        return sl_net_err_rawptr("quic: out of memory");
    }
    obj->ssl = s;
    obj->dom = c->dom;
    return sl_net_ok_rawptr((void *)obj);
}

SL_API sl_res_rawptr_str *sl_net_quic_accept_stream(void *cv, sl_until u) {
    sl_rt_need_fat_stack();
    sl_quic_obj *c = (sl_quic_obj *)cv;
    if (!c || !c->ssl || c->closed)
        return sl_net_err_rawptr("quic: connection closed");

    for (;;) {
        sl_quic_lock(c->dom);
        ERR_clear_error();
        SSL_handle_events(c->ssl);
        SSL *s = SSL_accept_stream(c->ssl, SSL_ACCEPT_STREAM_NO_BLOCK);
        if (s) {
            SSL_set_blocking_mode(s, 0);
            c->dom->refcnt++;
            sl_quic_unlock(c->dom);

            sl_quic_obj *obj = (sl_quic_obj *)calloc(1, sizeof(*obj));
            if (!obj) {
                sl_quic_lock(c->dom);
                SSL_free(s);
                sl_quic_unlock(c->dom);
                sl_quic_domain_unref(c->dom);
                return sl_net_err_rawptr("quic: out of memory");
            }
            obj->ssl = s;
            obj->dom = c->dom;
            return sl_net_ok_rawptr((void *)obj);
        }
        SSL_CONN_CLOSE_INFO ci;
        memset(&ci, 0, sizeof(ci));
        int is_closed = SSL_get_conn_close_info(c->ssl, &ci, sizeof(ci));
        unsigned seen = sl_quic_unlock_seen(c->dom);

        if (is_closed == 1)
            return sl_net_err_rawptr("connection closed");

        int w = sl_quic_wait(c->ssl, c->dom, seen, u);
        if (w == -2) return sl_net_err_rawptr("timeout");
        if (w < 0) return sl_net_err_rawptr("interrupted");
    }
}

SL_API long long sl_net_quic_stream_id(void *sv) {
    sl_quic_obj *s = (sl_quic_obj *)sv;
    if (!s || !s->ssl) return -1;
    sl_quic_lock(s->dom);
    uint64_t id = SSL_get_stream_id(s->ssl);
    sl_quic_unlock(s->dom);
    return (long long)id;
}

SL_API int sl_net_quic_stream_is_uni(void *sv) {
    sl_quic_obj *s = (sl_quic_obj *)sv;
    if (!s || !s->ssl) return 0;
    sl_quic_lock(s->dom);
    int st = SSL_get_stream_type(s->ssl);
    sl_quic_unlock(s->dom);
    return (st != SSL_STREAM_TYPE_BIDI) ? 1 : 0;
}

SL_API sl_res_bytes_str *sl_net_quic_stream_read(void *sv, int max_bytes,
                                                 sl_until u) {
    sl_rt_need_fat_stack();
    sl_quic_obj *s = (sl_quic_obj *)sv;
    if (!s || !s->ssl || s->closed)
        return sl_net_err_bytes("quic: stream closed");
    if (max_bytes <= 0)
        return sl_net_ok_bytes(sl_net_recv_bytes((const unsigned char *)"", 0));
    if (max_bytes > 1024 * 1024)
        max_bytes = 1024 * 1024;

    unsigned char *buf = (unsigned char *)malloc((size_t)max_bytes);
    if (!buf) return sl_net_err_bytes("quic: out of memory");

    for (;;) {
        size_t nread = 0;
        sl_quic_lock(s->dom);
        ERR_clear_error();
        SSL_handle_events(s->ssl);
        int r = SSL_read_ex(s->ssl, buf, (size_t)max_bytes, &nread);
        if (r == 1) {
            sl_quic_unlock(s->dom);
            sl_bytes *out = sl_net_recv_bytes(buf, (long long)nread);
            free(buf);
            return sl_net_ok_bytes(out);
        }
        int err = SSL_get_error(s->ssl, 0);
        int rstate = SSL_get_stream_read_state(s->ssl);
        uint64_t aec = 0;
        int has_aec = (rstate == SSL_STREAM_STATE_RESET_REMOTE) &&
                      (SSL_get_stream_read_error_code(s->ssl, &aec) == 1);
        char ebuf[256];
        ebuf[0] = '\0';
        if (err != SSL_ERROR_WANT_READ && err != SSL_ERROR_WANT_WRITE &&
            err != SSL_ERROR_ZERO_RETURN && rstate != SSL_STREAM_STATE_FINISHED)
            sl_quic_err_into(ebuf, sizeof(ebuf));
        unsigned seen = sl_quic_unlock_seen(s->dom);

        if (err == SSL_ERROR_ZERO_RETURN || rstate == SSL_STREAM_STATE_FINISHED) {
            free(buf);
            return sl_net_ok_bytes(sl_net_recv_bytes((const unsigned char *)"", 0));
        }
        if (rstate == SSL_STREAM_STATE_RESET_REMOTE) {
            char rbuf[64];
            snprintf(rbuf, sizeof(rbuf), "stream reset: %llu",
                     (unsigned long long)(has_aec ? aec : 0));
            free(buf);
            return sl_net_err_bytes(rbuf);
        }
        if (err != SSL_ERROR_WANT_READ && err != SSL_ERROR_WANT_WRITE) {
            free(buf);
            return sl_net_err_bytes(ebuf[0] ? ebuf : "quic read error");
        }
        int w = sl_quic_wait(s->ssl, s->dom, seen, u);
        if (w == -2) {
            free(buf);
            return sl_net_err_bytes("timeout");
        }
        if (w < 0) {
            free(buf);
            return sl_net_err_bytes("interrupted");
        }
    }
}

SL_API sl_res_i32_str *sl_net_quic_stream_write(void *sv, sl_bytes *data,
                                                sl_until u) {
    sl_rt_need_fat_stack();
    sl_quic_obj *s = (sl_quic_obj *)sv;
    if (!s || !s->ssl || s->closed)
        return sl_net_err_i32("quic: stream closed");
    if (!data || data->len == 0)
        return sl_net_ok_i32(0);

    for (;;) {
        size_t nwritten = 0;
        sl_quic_lock(s->dom);
        ERR_clear_error();
        int r = SSL_write_ex(s->ssl, data->ptr, (size_t)data->len, &nwritten);
        if (r == 1) {
            SSL_handle_events(s->ssl);
            sl_quic_unlock_sent(s->dom, s->ssl);
            return sl_net_ok_i32((int)nwritten);
        }
        int err = SSL_get_error(s->ssl, 0);
        char ebuf[256];
        ebuf[0] = '\0';
        if (err != SSL_ERROR_WANT_READ && err != SSL_ERROR_WANT_WRITE)
            sl_quic_err_into(ebuf, sizeof(ebuf));
        unsigned seen = sl_quic_unlock_seen(s->dom);

        if (err != SSL_ERROR_WANT_READ && err != SSL_ERROR_WANT_WRITE)
            return sl_net_err_i32(ebuf[0] ? ebuf : "quic write error");

        int w = sl_quic_wait(s->ssl, s->dom, seen, u);
        if (w == -2) return sl_net_err_i32("timeout");
        if (w < 0) return sl_net_err_i32("interrupted");
    }
}

SL_API sl_res_bool_str *sl_net_quic_stream_conclude(void *sv) {
    sl_rt_need_fat_stack();
    sl_quic_obj *s = (sl_quic_obj *)sv;
    if (!s || !s->ssl || s->closed)
        return sl_net_err_bool("quic: stream closed");
    sl_quic_lock(s->dom);
    ERR_clear_error();
    int r = SSL_stream_conclude(s->ssl, 0);
    SSL_handle_events(s->ssl);
    char ebuf[256];
    ebuf[0] = '\0';
    if (r != 1) sl_quic_err_into(ebuf, sizeof(ebuf));
    sl_quic_unlock_sent(s->dom, s->ssl);
    if (r != 1) return sl_net_err_bool(ebuf[0] ? ebuf : "quic conclude failed");
    return sl_net_ok_bool(1);
}

SL_API void sl_net_quic_stream_reset(void *sv, long long err_code) {
    sl_rt_need_fat_stack();
    sl_quic_obj *s = (sl_quic_obj *)sv;
    if (!s || !s->ssl || s->closed) return;
    SSL_STREAM_RESET_ARGS args;
    memset(&args, 0, sizeof(args));
    args.quic_error_code = (uint64_t)err_code;
    sl_quic_lock(s->dom);
    (void)SSL_stream_reset(s->ssl, &args, sizeof(args));
    SSL_handle_events(s->ssl);
    sl_quic_unlock_sent(s->dom, s->ssl);
}

SL_API void sl_net_quic_stream_close(void *sv) {
    sl_rt_need_fat_stack();
    sl_quic_obj *s = (sl_quic_obj *)sv;
    if (!s) return;
    sl_quic_domain *dom = s->dom;
    if (s->ssl && !s->closed) {
        s->closed = 1;
        sl_quic_lock(dom);
        SSL_free(s->ssl);
        s->ssl = NULL;
        sl_quic_unlock(dom);
    }
    free(s);
    sl_quic_domain_unref(dom);
}

#else /* !SL_HAVE_QUIC */

SL_API sl_res_rawptr_str *sl_net_quic_client_ctx(const char *ca_path) {
    (void)ca_path;
    return sl_net_err_rawptr("quic requires OpenSSL 3.5 or newer");
}
SL_API sl_res_rawptr_str *sl_net_quic_server_ctx(const char *cert_path,
                                                 const char *key_path) {
    (void)cert_path; (void)key_path;
    return sl_net_err_rawptr("quic requires OpenSSL 3.5 or newer");
}
SL_API sl_res_rawptr_str *sl_net_quic_dial(const char *host, int port,
                                           void *ctxv, sl_until u) {
    (void)host; (void)port; (void)ctxv; (void)u;
    return sl_net_err_rawptr("quic requires OpenSSL 3.5 or newer");
}
SL_API sl_res_rawptr_str *sl_net_quic_listen(const char *host, int port,
                                             void *ctxv) {
    (void)host; (void)port; (void)ctxv;
    return sl_net_err_rawptr("quic requires OpenSSL 3.5 or newer");
}
SL_API long long sl_net_quic_listener_port(void *lv) { (void)lv; return 0; }
SL_API sl_res_rawptr_str *sl_net_quic_accept(void *lv, sl_until u) {
    (void)lv; (void)u;
    return sl_net_err_rawptr("quic requires OpenSSL 3.5 or newer");
}
SL_API void sl_net_quic_listener_close(void *lv) { (void)lv; }
SL_API const char *sl_net_quic_alpn(void *cv) { (void)cv; return sl_strdup(""); }
SL_API void sl_net_quic_close(void *cv, long long err_code, const char *reason) {
    (void)cv; (void)err_code; (void)reason;
}
SL_API sl_res_rawptr_str *sl_net_quic_open_stream(void *cv, int uni) {
    (void)cv; (void)uni;
    return sl_net_err_rawptr("quic requires OpenSSL 3.5 or newer");
}
SL_API sl_res_rawptr_str *sl_net_quic_accept_stream(void *cv, sl_until u) {
    (void)cv; (void)u;
    return sl_net_err_rawptr("quic requires OpenSSL 3.5 or newer");
}
SL_API long long sl_net_quic_stream_id(void *sv) { (void)sv; return -1; }
SL_API int sl_net_quic_stream_is_uni(void *sv) { (void)sv; return 0; }
SL_API sl_res_bytes_str *sl_net_quic_stream_read(void *sv, int max_bytes,
                                                 sl_until u) {
    (void)sv; (void)max_bytes; (void)u;
    return sl_net_err_bytes("quic requires OpenSSL 3.5 or newer");
}
SL_API sl_res_i32_str *sl_net_quic_stream_write(void *sv, sl_bytes *data,
                                                sl_until u) {
    (void)sv; (void)data; (void)u;
    return sl_net_err_i32("quic requires OpenSSL 3.5 or newer");
}
SL_API sl_res_bool_str *sl_net_quic_stream_conclude(void *sv) {
    (void)sv;
    return sl_net_err_bool("quic requires OpenSSL 3.5 or newer");
}
SL_API void sl_net_quic_stream_reset(void *sv, long long err_code) {
    (void)sv; (void)err_code;
}
SL_API void sl_net_quic_stream_close(void *sv) { (void)sv; }

#endif /* SL_HAVE_QUIC */
