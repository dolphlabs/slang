/* Signatures for the 'net' package's native functions (including
 * net.tls_*) -- see native.c's native_check/native_gen for the
 * table-driven dispatch these plug into, and internal.h for the
 * NatSig/NatArgKind types. is_tls entries gate TLS_RUNTIME
 * (runtime_tls.c) plus the -lssl/-lcrypto link flags. */

#include "../internal.h"

const NatSig NET_SIGS[] = {
    {"net", "listen", 1, {NA_INT}, "result[i32,str]", 0},
    {"net", "port", 1, {NA_INT}, "result[i32,str]", 0},
    {"net", "accept", 1, {NA_INT}, "result[i32,str]", 0},
    {"net", "dial", 2, {NA_STR, NA_INT}, "result[i32,str]", 0},
    /* dial bounded by a deadline: the lookup and the connect together */
    {"net", "dial_until", 3, {NA_STR, NA_INT, NA_UNTIL}, "result[i32,str]", 0},
    {"net", "lookup_srv_until", 2, {NA_STR, NA_UNTIL}, "result[[str],str]", 0},
    {"net", "lookup_txt_until", 2, {NA_STR, NA_UNTIL}, "result[[str],str]", 0},
    /* Unix-domain stream sockets; the fds work with every fd-based call */
    {"net", "dial_unix", 2, {NA_STR, NA_UNTIL}, "result[i32,str]", 0},
    {"net", "listen_unix", 1, {NA_STR}, "result[i32,str]", 0},
    {"net", "send", 2, {NA_INT, NA_BYTES}, "result[i32,str]", 0},
    {"net", "recv", 2, {NA_INT, NA_INT}, "result[bytes,str]", 0},
    /* Deadline-bounded variants. Same result type as the plain calls,
     * with one reserved error string: exactly "timeout" when the
     * deadline passed with the operation incomplete. Without these a
     * server has no defence against a peer that opens a connection and
     * then neither sends nor reads -- the task parks on the reactor
     * forever, holding its stack and everything it references. */
    {"net", "recv_until", 3, {NA_INT, NA_INT, NA_UNTIL}, "result[bytes,str]", 0},
    {"net", "send_until", 3, {NA_INT, NA_BYTES, NA_UNTIL}, "result[i32,str]", 0},
    {"net", "close", 1, {NA_INT}, NULL, 0},
    /* Is an IDLE connection still reusable? True only when the peer has
     * neither closed nor sent anything. Non-blocking and non-consuming
     * (MSG_PEEK | MSG_DONTWAIT), so it costs one syscall and no latency.
     * Exists for connection pools: recv_until cannot do this job, because
     * it checks its deadline BEFORE touching the socket -- an
     * already-expired deadline reports "timeout" without ever looking,
     * which would call every dead connection alive. */
    {"net", "idle_alive", 1, {NA_INT}, "bool", 0},
    {"net", "nonblock", 1, {NA_INT}, "result[bool,str]", 0},
    /* listeners passed in by proc.spawn_fds or systemd socket activation
       (LISTEN_FDS); empty when there are none */
    {"net", "inherited", 0, {0}, "[i32]", 0},
    /* A file's bytes (from fs.open) to a socket: count bytes from off, or
     * to the end of the file for a negative count. sendfile(2) on Linux
     * and macOS, so the bytes never pass through the program. Returns the
     * count sent, short only if the file ended first. */
    {"net", "send_file", 4, {NA_INT, NA_INT, NA_I64, NA_I64}, "result[int,str]", 0},
    {"net", "send_file_until", 5, {NA_INT, NA_INT, NA_I64, NA_I64, NA_UNTIL},
     "result[int,str]", 0},
    /* A listener on one address with options: "reuseport" (one accept
     * queue per socket, the kernel spreading connections), "v6only",
     * "backlog=N", "fastopen=N". host is an IP literal or "" (any IPv4). */
    {"net", "listen_with", 3, {NA_STR, NA_INT, NA_STR}, "result[i32,str]", 0},
    /* Socket options by name: nodelay, keepalive, keepidle, keepintvl,
     * keepcnt, quickack, rcvbuf, sndbuf, linger, broadcast, ttl,
     * multicast_ttl, multicast_loop. Booleans are 0/1, times seconds. */
    {"net", "set_opt", 3, {NA_INT, NA_STR, NA_INT}, "result[bool,str]", 0},
    {"net", "get_opt", 2, {NA_INT, NA_STR}, "result[int,str]", 0},
    /* UDP. An address (udp_addr, recv_from's second element) is an opaque
     * bytes value send_to takes back as is; addr_str prints it. recv_from
     * gives [data, sender]; a datagram over max is the error "truncated".
     * udp_bind_shared lets several sockets bind one port (multicast). */
    {"net", "udp_bind", 2, {NA_STR, NA_INT}, "result[i32,str]", 0},
    {"net", "udp_bind_shared", 2, {NA_STR, NA_INT}, "result[i32,str]", 0},
    {"net", "udp_dial", 3, {NA_STR, NA_INT, NA_UNTIL}, "result[i32,str]", 0},
    {"net", "udp_addr", 3, {NA_STR, NA_INT, NA_UNTIL}, "result[bytes,str]", 0},
    {"net", "addr_str", 1, {NA_BYTES}, "str", 0},
    {"net", "send_to", 3, {NA_INT, NA_BYTES, NA_BYTES}, "result[i32,str]", 0},
    {"net", "send_to_until", 4, {NA_INT, NA_BYTES, NA_BYTES, NA_UNTIL},
     "result[i32,str]", 0},
    {"net", "recv_from", 2, {NA_INT, NA_INT}, "result[[bytes],str]", 0},
    {"net", "recv_from_until", 3, {NA_INT, NA_INT, NA_UNTIL},
     "result[[bytes],str]", 0},
    {"net", "udp_join", 3, {NA_INT, NA_STR, NA_STR}, "result[bool,str]", 0},
    {"net", "udp_leave", 3, {NA_INT, NA_STR, NA_STR}, "result[bool,str]", 0},
    /* Half-close, endpoint inspection, batch UDP (sendmmsg/recvmmsg),
     * Unix SOCK_DGRAM, socketpair, and SCM_RIGHTS FD passing. */
    {"net", "shutdown", 2, {NA_INT, NA_STR}, "result[bool,str]", 0},
    {"net", "shutdown_read", 1, {NA_INT}, "result[bool,str]", 0},
    {"net", "shutdown_write", 1, {NA_INT}, "result[bool,str]", 0},
    {"net", "local_addr", 1, {NA_INT}, "result[str,str]", 0},
    {"net", "peer_addr", 1, {NA_INT}, "result[str,str]", 0},
    {"net", "send_batch_until", 4, {NA_INT, NA_ARR_BYTES, NA_BYTES, NA_UNTIL},
     "result[i32,str]", 0},
    {"net", "recv_batch_until", 4, {NA_INT, NA_INT, NA_INT, NA_UNTIL},
     "result[[bytes],str]", 0},
    {"net", "unix_dgram_bind", 1, {NA_STR}, "result[i32,str]", 0},
    {"net", "unix_dgram_dial", 1, {NA_STR}, "result[i32,str]", 0},
    {"net", "unix_pair", 0, {0}, "result[[i32],str]", 0},
    {"net", "send_fd_until", 4, {NA_INT, NA_BYTES, NA_INT, NA_UNTIL},
     "result[i32,str]", 0},
    {"net", "recv_fd_until", 2, {NA_INT, NA_UNTIL}, "result[i32,str]", 0},
    {"net", "tls_server_ctx", 2, {NA_STR, NA_STR}, "result[rawptr,str]", 1},
    {"net", "tls_client_ctx", 1, {NA_STR}, "result[rawptr,str]", 1},
    {"net", "tls_accept", 2, {NA_INT, NA_RAWPTR}, "result[rawptr,str]", 1},
    {"net", "tls_accept_fd", 3, {NA_INT, NA_RAWPTR, NA_UNTIL},
     "result[rawptr,str]", 1},
    {"net", "tls_peer", 1, {NA_RAWPTR}, "str", 1},
    {"net", "tls_dial", 3, {NA_STR, NA_INT, NA_RAWPTR}, "result[rawptr,str]",
     1},
    /* tls_dial with one deadline over lookup, connect and handshake */
    {"net", "tls_dial_until", 4, {NA_STR, NA_INT, NA_RAWPTR, NA_UNTIL},
     "result[rawptr,str]", 1},
    /* STARTTLS on an fd from net.dial; see sl_net_tls_upgrade */
    {"net", "tls_upgrade", 3, {NA_INT, NA_STR, NA_RAWPTR},
     "result[rawptr,str]", 1},
    {"net", "tls_upgrade_until", 4, {NA_INT, NA_STR, NA_RAWPTR, NA_UNTIL},
     "result[rawptr,str]", 1},
    {"net", "tls_send", 2, {NA_RAWPTR, NA_BYTES}, "result[i32,str]", 1},
    {"net", "tls_recv", 2, {NA_RAWPTR, NA_INT}, "result[bytes,str]", 1},
    {"net", "tls_recv_until", 3, {NA_RAWPTR, NA_INT, NA_UNTIL},
     "result[bytes,str]", 1},
    {"net", "tls_send_until", 3, {NA_RAWPTR, NA_BYTES, NA_UNTIL},
     "result[i32,str]", 1},
    {"net", "tls_close", 1, {NA_RAWPTR}, NULL, 1},
    /* frees a tls_server_ctx / tls_client_ctx context */
    {"net", "tls_ctx_free", 1, {NA_RAWPTR}, NULL, 1},
    /* idle_alive for a TLS connection: also false when OpenSSL already
       holds decrypted-but-unread bytes (a close_notify, or anything). */
    /* send_file over TLS: through one pooled 64 KB chunk */
    {"net", "tls_send_file", 4, {NA_RAWPTR, NA_INT, NA_I64, NA_I64},
     "result[int,str]", 1},
    {"net", "tls_send_file_until", 5,
     {NA_RAWPTR, NA_INT, NA_I64, NA_I64, NA_UNTIL}, "result[int,str]", 1},
    {"net", "tls_idle_alive", 1, {NA_RAWPTR}, "bool", 1},
    {"net", "tls_ctx_require_client", 2, {NA_RAWPTR, NA_STR}, "result[bool,str]", 1},
    {"net", "tls_ctx_use_cert", 3, {NA_RAWPTR, NA_STR, NA_STR}, "result[bool,str]", 1},
    {"net", "tls_ctx_add_sni", 4, {NA_RAWPTR, NA_STR, NA_STR, NA_STR},
     "result[bool,str]", 1},
    /* ALPN: negotiate h2 vs http/1.1 in the handshake (RFC 7301) */
    {"net", "tls_ctx_alpn", 2, {NA_RAWPTR, NA_STR}, "result[bool,str]", 1},
    {"net", "tls_alpn", 1, {NA_RAWPTR}, "str", 1},
    /* The peer's certificate chain, leaf first, as concatenated DER
       (x509.parse_der reads it): the client's identity under mTLS */
    {"net", "tls_peer_certs", 1, {NA_RAWPTR}, "bytes", 1},
    /* Production TLS hardening: session resumption, protocol/cipher policy,
       zero-downtime cert hot-reload (files and PEM), and OCSP stapling. */
    {"net", "tls_ctx_session_cache", 2, {NA_RAWPTR, NA_INT}, "result[bool,str]", 1},
    {"net", "tls_reused", 1, {NA_RAWPTR}, "bool", 1},
    {"net", "tls_version", 1, {NA_RAWPTR}, "str", 1},
    {"net", "tls_cipher", 1, {NA_RAWPTR}, "str", 1},
    {"net", "tls_ctx_min_version", 2, {NA_RAWPTR, NA_STR}, "result[bool,str]", 1},
    {"net", "tls_ctx_max_version", 2, {NA_RAWPTR, NA_STR}, "result[bool,str]", 1},
    {"net", "tls_ctx_ciphers", 3, {NA_RAWPTR, NA_STR, NA_STR}, "result[bool,str]", 1},
    {"net", "tls_ctx_use_cert_pem", 3, {NA_RAWPTR, NA_STR, NA_STR}, "result[bool,str]", 1},
    {"net", "tls_ctx_reload_cert", 3, {NA_RAWPTR, NA_STR, NA_STR}, "result[bool,str]", 1},
    {"net", "tls_ctx_set_sni_pem", 4, {NA_RAWPTR, NA_STR, NA_STR, NA_STR}, "result[bool,str]", 1},
    {"net", "tls_ctx_set_ocsp_staple", 2, {NA_RAWPTR, NA_BYTES}, "result[bool,str]", 1},
    {"net", "tls_ctx_request_ocsp", 2, {NA_RAWPTR, NA_INT}, "result[bool,str]", 1},
    {"net", "tls_ocsp_response", 1, {NA_RAWPTR}, "bytes", 1},
    /* QUIC transport (RFC 9000/9001/9002 over OpenSSL 3.5+). */
    {"net", "quic_client_ctx", 1, {NA_STR}, "result[rawptr,str]", 1},
    {"net", "quic_server_ctx", 2, {NA_STR, NA_STR}, "result[rawptr,str]", 1},
    {"net", "quic_dial", 4, {NA_STR, NA_INT, NA_RAWPTR, NA_UNTIL}, "result[rawptr,str]", 1},
    {"net", "quic_listen", 3, {NA_STR, NA_INT, NA_RAWPTR}, "result[rawptr,str]", 1},
    {"net", "quic_listener_port", 1, {NA_RAWPTR}, "int", 1},
    {"net", "quic_accept", 2, {NA_RAWPTR, NA_UNTIL}, "result[rawptr,str]", 1},
    {"net", "quic_listener_close", 1, {NA_RAWPTR}, NULL, 1},
    {"net", "quic_alpn", 1, {NA_RAWPTR}, "str", 1},
    {"net", "quic_close", 3, {NA_RAWPTR, NA_I64, NA_STR}, NULL, 1},
    {"net", "quic_open_stream", 2, {NA_RAWPTR, NA_INT}, "result[rawptr,str]", 1},
    {"net", "quic_accept_stream", 2, {NA_RAWPTR, NA_UNTIL}, "result[rawptr,str]", 1},
    {"net", "quic_stream_id", 1, {NA_RAWPTR}, "int", 1},
    {"net", "quic_stream_is_uni", 1, {NA_RAWPTR}, "bool", 1},
    {"net", "quic_stream_read", 3, {NA_RAWPTR, NA_INT, NA_UNTIL}, "result[bytes,str]", 1},
    {"net", "quic_stream_write", 3, {NA_RAWPTR, NA_BYTES, NA_UNTIL}, "result[i32,str]", 1},
    {"net", "quic_stream_conclude", 1, {NA_RAWPTR}, "result[bool,str]", 1},
    {"net", "quic_stream_reset", 2, {NA_RAWPTR, NA_I64}, NULL, 1},
    {"net", "quic_stream_close", 1, {NA_RAWPTR}, NULL, 1},
};

const int NET_SIGS_LEN = sizeof(NET_SIGS) / sizeof(NET_SIGS[0]);
