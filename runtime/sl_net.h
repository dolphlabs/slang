/* What sl_net.c gives the rest of the program: its types, macros and
 * prototypes. Read before sl_net.c itself, and by every unit of a split --dev
 * build (emit_runtime_file, src/codegen/program.c). */
#ifndef SL_NET_H
#define SL_NET_H

#ifdef SLANG_NET_DNS
SL_API sl_res__str__str *sl_net_lookup_srv_until(const char *name, sl_until u);
SL_API sl_res__str__str *sl_net_lookup_txt_until(const char *name, sl_until u);
#endif
SL_API void sl_reactor_start(void);
SL_API sl_res_i32_str *sl_net_listen(int port);
SL_API sl_res_i32_str *sl_net_port(int lfd);
SL_API sl_res_i32_str *sl_net_accept(int lfd);
SL_API sl_res_i32_str *sl_net_dial(const char *host, int port);
SL_API sl_res_i32_str *sl_net_dial_until(const char *host, int port,
    sl_until u);
SL_API sl_res_i32_str *sl_net_dial_unix(const char *path, sl_until u);
SL_API sl_res_i32_str *sl_net_listen_unix(const char *path);
SL_API sl_res_i32_str *sl_net_send(int fd, sl_bytes *data);
SL_API sl_res_i32_str *sl_net_send_until(int fd, sl_bytes *data, sl_until u);
SL_API sl_res_bytes_str *sl_net_recv(int fd, int max);
SL_API sl_res_bytes_str *sl_net_recv_until(int fd, int max, sl_until u);
SL_API bool sl_net_idle_alive(int fd);
SL_API void sl_net_close(int fd);
SL_API sl_res_bool_str *sl_net_nonblock(int fd);
SL_API sl_res_i32_str *sl_net_udp_bind(const char *host, int port);
SL_API sl_res_i32_str *sl_net_udp_bind_shared(const char *host, int port);
SL_API sl_res_i32_str *sl_net_udp_dial(const char *host, int port, sl_until u);
SL_API sl_res_bytes_str *sl_net_udp_addr(const char *host, int port,
    sl_until u);
SL_API const char *sl_net_addr_str(sl_bytes *b);
SL_API sl_res_i32_str *sl_net_send_to(int fd, sl_bytes *data, sl_bytes *to);
SL_API sl_res_i32_str *sl_net_send_to_until(int fd, sl_bytes *data,
    sl_bytes *to, sl_until u);
SL_API sl_res__bytes__str *sl_net_recv_from(int fd, int max);
SL_API sl_res__bytes__str *sl_net_recv_from_until(int fd, int max, sl_until u);
SL_API sl_res_bool_str *sl_net_udp_join(int fd, const char *group,
    const char *iface);
SL_API sl_res_bool_str *sl_net_udp_leave(int fd, const char *group,
    const char *iface);
SL_API sl_res_i32_str *sl_net_listen_with(const char *host, int port,
    const char *opts);
SL_API sl_res_bool_str *sl_net_set_opt(int fd, const char *name, int value);
SL_API sl_res_int_str *sl_net_get_opt(int fd, const char *name);
SL_API sl_res_int_str *sl_net_send_file(int sock, int file, long long off,
    long long count);
SL_API sl_res_int_str *sl_net_send_file_until(int sock, int file,
    long long off, long long count, sl_until u);
SL_API sl_arr *sl_net_inherited(void);
SL_API int sl_link_fault_kind(int e);
SL_API sl_fault sl_link_fault_errno(int e);
SL_API sl_fault sl_link_fault_op(const char *op, int e);
SL_API sl_res_link_fault sl_link_ok_link(sl_link v);
SL_API sl_res_link_fault sl_link_err_link(sl_fault f);
SL_API sl_res_int_fault sl_link_ok_int(long long v);
SL_API sl_res_int_fault sl_link_err_int(sl_fault f);
SL_API sl_fault sl_link_wrong_half(int writing);
SL_API sl_res_int_fault sl_link_send_ptr(sl_link *l, const unsigned char *ptr,
    long long len, sl_until u);
SL_API sl_res_link_fault sl_link_listen(long long port);
SL_API sl_res_link_fault sl_link_listen_reuse(long long port, long long reuse);
SL_API sl_res_link_fault sl_link_accept(sl_link *ln, sl_until u);
SL_API sl_res_link_fault sl_link_dial(const char *host, long long port,
    sl_until u);
SL_API sl_res_int_fault sl_link_send(sl_link *l, sl_wire w, sl_until u);
SL_API sl_res_int_fault sl_link_send_bytes(sl_link *l,
    const unsigned char *ptr, long long len, sl_until u);
SL_API sl_res_int_fault sl_link_send_static(sl_link *l, sl_bytes b, sl_until u);
SL_API sl_res_int_fault sl_link_recv(sl_link *l, sl_wire w, sl_until u);
SL_API sl_res_link_fault sl_link_split(sl_link *l);
SL_API sl_bytes *sl_link_peer_certs(sl_link *l);
SL_API long long sl_link_port(sl_link *l);
SL_API sl_peer sl_link_peer(sl_link *l);
SL_API sl_res_bool_str *sl_net_shutdown(int fd, const char *how);
SL_API sl_res_bool_str *sl_net_shutdown_read(int fd);
SL_API sl_res_bool_str *sl_net_shutdown_write(int fd);
SL_API sl_res_str_str *sl_net_local_addr(int fd);
SL_API sl_res_str_str *sl_net_peer_addr(int fd);
SL_API sl_res_i32_str *sl_net_send_batch_until(int fd, sl_arr *payloads,
    sl_bytes *to, sl_until u);
SL_API sl_res__bytes__str *sl_net_recv_batch_until(int fd, int max_msgs,
    int max_bytes, sl_until u);
SL_API sl_res_i32_str *sl_net_unix_dgram_bind(const char *path);
SL_API sl_res_i32_str *sl_net_unix_dgram_dial(const char *path);
SL_API sl_res__i32__str *sl_net_unix_pair(void);
SL_API sl_res_i32_str *sl_net_send_fd_until(int sock, sl_bytes *payload,
    int fd_to_send, sl_until u);
SL_API sl_res_i32_str *sl_net_recv_fd_until(int sock, sl_until u);

#endif
