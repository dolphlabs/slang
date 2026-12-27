/* What sl_quic.c gives the rest of the program: its types, macros and
 * prototypes. Read before sl_quic.c itself, and by every unit of a split --dev
 * build (emit_runtime_file, src/codegen/program.c). */
#ifndef SL_QUIC_H
#define SL_QUIC_H

SL_API sl_res_rawptr_str *sl_net_quic_client_ctx(const char *ca_path);
SL_API sl_res_rawptr_str *sl_net_quic_server_ctx(const char *cert_path,
    const char *key_path);
SL_API sl_res_rawptr_str *sl_net_quic_dial(const char *host, int port,
    void *ctxv, sl_until u);
SL_API sl_res_rawptr_str *sl_net_quic_listen(const char *host, int port,
    void *ctxv);
SL_API long long sl_net_quic_listener_port(void *lv);
SL_API sl_res_rawptr_str *sl_net_quic_accept(void *lv, sl_until u);
SL_API void sl_net_quic_listener_close(void *lv);
SL_API const char *sl_net_quic_alpn(void *cv);
SL_API void sl_net_quic_close(void *cv, long long err_code, const char *reason);
SL_API sl_res_rawptr_str *sl_net_quic_open_stream(void *cv, int uni);
SL_API sl_res_rawptr_str *sl_net_quic_accept_stream(void *cv, sl_until u);
SL_API long long sl_net_quic_stream_id(void *sv);
SL_API int sl_net_quic_stream_is_uni(void *sv);
SL_API sl_res_bytes_str *sl_net_quic_stream_read(void *sv, int max_bytes,
    sl_until u);
SL_API sl_res_i32_str *sl_net_quic_stream_write(void *sv, sl_bytes *data,
    sl_until u);
SL_API sl_res_bool_str *sl_net_quic_stream_conclude(void *sv);
SL_API void sl_net_quic_stream_reset(void *sv, long long err_code);
SL_API void sl_net_quic_stream_close(void *sv);

#endif
