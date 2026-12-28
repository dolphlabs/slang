/* What sl_tls.c gives the rest of the program: its types, macros and
 * prototypes. Read before sl_tls.c itself, and by every unit of a split --dev
 * build (emit_runtime_file, src/codegen/program.c). */
#ifndef SL_TLS_H
#define SL_TLS_H

SL_API sl_res_rawptr_str *sl_net_tls_server_ctx(const char *cert_path,
    const char *key_path);
SL_API sl_res_rawptr_str *sl_net_tls_client_ctx(const char *ca_path);
SL_API void sl_net_tls_ctx_free(void *ctxv);
SL_API sl_res_rawptr_str *sl_net_tls_accept(int lfd, void *ctxv);
SL_API sl_res_rawptr_str *sl_net_tls_accept_fd(int cfd, void *ctxv, sl_until u);
SL_API const char *sl_net_tls_peer(void *sslv);
SL_API sl_res_rawptr_str *sl_net_tls_dial(const char *host, int port,
    void *ctxv);
SL_API sl_res_rawptr_str *sl_net_tls_dial_until(const char *host, int port,
    void *ctxv, sl_until u);
SL_API sl_res_rawptr_str *sl_net_tls_upgrade(int fd, const char *host,
    void *ctxv);
SL_API sl_res_rawptr_str *sl_net_tls_upgrade_until(int fd, const char *host,
    void *ctxv, sl_until u);
SL_API sl_res_i32_str *sl_net_tls_send(void *sslv, sl_bytes *data);
SL_API sl_res_i32_str *sl_net_tls_send_until(void *sslv, sl_bytes *data,
    sl_until u);
SL_API sl_res_int_str *sl_net_tls_send_file(void *sslv, int file,
    long long off, long long count);
SL_API sl_res_int_str *sl_net_tls_send_file_until(void *sslv, int file,
    long long off, long long count, sl_until u);
SL_API sl_res_bytes_str *sl_net_tls_recv(void *sslv, int max);
SL_API sl_res_bytes_str *sl_net_tls_recv_until(void *sslv, int max, sl_until u);
SL_API sl_res_bool_str *sl_net_tls_ctx_require_client(void *ctxv,
    const char *ca_path);
SL_API sl_res_bool_str *sl_net_tls_ctx_use_cert(void *ctxv, const char *cert,
    const char *key);
SL_API sl_res_bool_str *sl_net_tls_ctx_reload_cert(void *ctxv,
    const char *cert, const char *key);
SL_API sl_res_bool_str *sl_net_tls_ctx_use_cert_pem(void *ctxv,
    const char *chain_pem, const char *key_pem);
SL_API sl_res_bool_str *sl_net_tls_ctx_add_sni(void *ctxv, const char *host,
    const char *cert, const char *key);
SL_API sl_res_bool_str *sl_net_tls_ctx_set_sni_pem(void *ctxv,
    const char *host, const char *chain_pem, const char *key_pem);
SL_API bool sl_net_tls_idle_alive(void *sslv);
SL_API void sl_net_tls_close(void *sslv);
SL_API sl_res_bool_str *sl_net_tls_ctx_alpn(void *ctxv, const char *protos);
SL_API const char *sl_net_tls_alpn(void *sslv);
SL_API sl_bytes *sl_net_tls_peer_certs(void *sslv);
SL_API sl_res_int_fault sl_link_tls_accept(sl_link *l, void *ctxv, sl_until u);
SL_API sl_res_bool_str *sl_net_tls_ctx_session_cache(void *ctxv, int enabled);
SL_API bool sl_net_tls_reused(void *sslv);
SL_API const char *sl_net_tls_version(void *sslv);
SL_API const char *sl_net_tls_cipher(void *sslv);
SL_API sl_res_bool_str *sl_net_tls_ctx_min_version(void *ctxv, const char *ver);
SL_API sl_res_bool_str *sl_net_tls_ctx_max_version(void *ctxv, const char *ver);
SL_API sl_res_bool_str *sl_net_tls_ctx_ciphers(void *ctxv,
    const char *tls12_list, const char *tls13_suites);
SL_API sl_res_bool_str *sl_net_tls_ctx_set_ocsp_staple(void *ctxv,
    sl_bytes *der);
SL_API sl_res_bool_str *sl_net_tls_ctx_request_ocsp(void *ctxv, int enabled);
SL_API sl_bytes *sl_net_tls_ocsp_response(void *sslv);

#endif
