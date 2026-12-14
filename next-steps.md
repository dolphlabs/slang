# next steps

Active networking and ecosystem queue for `slang` and `zokor`, written `2026-12-04`.
Follow `AGENTS.md` on every item: one branch off an up-to-date `dev` per item, never stack PRs, prove fixes with failing-then-passing tests (`make test`), update docs (`make docs`) when public APIs change, and tick items here with the PR number (plus before/after measurements on hot-path or latency work) once merged to `dev`.

> **Already landed (`pprof`):** Built-in CPU/heap profiling and `SIGQUIT` live task dumps already shipped in commit `dffc40d1` (`runtime.task_dump()`, `runtime.cpu_profile(duration_ms)`, `runtime.heap_profile()`, and `runtime.pprof_text(path)` serving `/debug/pprof/`, `/debug/pprof/tasks`, `/debug/pprof/heap`, `/debug/pprof/cpu?ms=500`, and `/debug/pprof/stats`). Only optional follow-ups remain (binary `pprof.pb.gz` export for `go tool pprof` and a convenience route helper in `zokor`).

Work top to bottom:

- [x] **1. `httpc` streaming bodies, ALPN HTTP/2 pooling, and proxy support** (`stdlib/httpc/httpc.sl`, `stdlib/http2/`, `docs/packages/httpc.md`, landed on `feat/httpc-stream-h2-proxy`):
  Added streaming request/response bodies (`open`, `client_open`, `StreamResponse`, `set_body_stream`), automatic TLS ALPN `h2` vs `http/1.1` negotiation with multiplexed `http2` connection pooling, `HTTP_PROXY` / `HTTPS_PROXY` / `NO_PROXY` and HTTPS `CONNECT` tunneling, tests, and `make docs`.

- [x] **2. Non-blocking `stdlib/dns` + Happy Eyeballs (RFC 8305) inside `net.dial` and `tls_dial`** (`runtime/sl_resolver.c`, `runtime/sl_net.c`, `stdlib/dns/`, `docs/packages/`):
  Added reactor-native non-blocking UDP/TCP DNS resolution with TTL + RFC 2308 negative caching, `/etc/resolv.conf` + `/etc/hosts` + `nsswitch.conf` + macOS `/etc/resolver` OS fallback, RFC 8305 Happy Eyeballs (50 ms resolution delay + 250 ms connect stagger) across `net.dial`, `net.dial_until`, `net.tls_dial`, `net.tls_dial_until`, `link_dial`, and `net.udp_dial`/`udp_addr`, plus `dns.dial_until` in `stdlib/dns`. Before/after (macOS): 200 `localhost` dials improved from `67,712 µs` (`OS getaddrinfo`) to `12,390 µs` (`5.46x`), cached DNS dials averaged `58.9 µs` (`11,785 µs` / 200 dials vs `1,521 µs` uncached), slow 1500 ms `AAAA` + fast `A` connected in `51 ms`, blackholed primary IP failover took `252 ms`, and 8 concurrent `100 ms`-deadline silent lookups cancelled cleanly in `100 ms` wall time.

- [x] **3. Unified HTTP/1.1 + HTTP/2 TLS server (ALPN auto-dispatch) & streaming reverse proxy** (`stdlib/http/`, `stdlib/http2/`, `stdlib/httpc/`, `src/codegen/pkg_net/`, `runtime/sl_tls.c`):
  Added `net.tls_accept_fd` and `net.tls_peer`, pure HTTP/1.1 framing & RFC 9110 hop-by-hop helpers (`http.parse_stream`, `http.is_hop_by_hop`, `http.connection_tokens`, `http.header_pairs`, `http.reason_phrase`, `http.serialize_for`), flow-controlled `http2` streaming response acks (`stream_data_sync_msg`, `stream_open_response_msg`, and RFC 9113 `HEAD` content-length fix in `stdlib/http2/client.sl`), the unified TLS ALPN `"h2,http/1.1"` server (`http2.serve_tls`, `serve_tls_conn`, `serve_tls_fn`, `ServerConfig`, `ResponseWriter`), and `httpc.ReverseProxy` (`new_reverse_proxy`, `new_reverse_proxy_with_client`, `proxy_serve`) with upstream H1/H2 pooling, hop-by-hop stripping, `X-Forwarded-*`, incremental streaming + backpressure, `make docs`, and `tests/http2_unified_tls` + `tests/httpc_reverse_proxy`.

- [x] **4. Production TLS hardening** (`runtime/sl_tls.c`, `src/codegen/pkg_net/`, `stdlib/acme/`, `docs/packages/net.md`, `tests/tls_hardening/`):
  Added per-`SSL_CTX` thread-safe hardened state, TLS 1.2+ floor, server & client session cache/ticket resumption (`net.tls_ctx_session_cache`, `net.tls_reused`, refusing resumption on mTLS contexts and disabling tickets under `tls_ctx_require_client`), explicit min/max TLS version and cipher suite configuration (`net.tls_ctx_min_version`, `net.tls_ctx_max_version`, `net.tls_ctx_ciphers`, `net.tls_version`, `net.tls_cipher`), zero-downtime certificate hot-reload (`net.tls_ctx_use_cert_pem`, `net.tls_ctx_reload_cert`, `net.tls_ctx_set_sni_pem`, plus `acme.apply`, `acme.apply_default`, and `acme.renew_and_apply`), and OCSP stapling for both TLS 1.2 and TLS 1.3 multi-stapling (`net.tls_ctx_set_ocsp_staple`, `net.tls_ctx_request_ocsp`, `net.tls_ocsp_response`), with `tests/tls_hardening` and `make docs`.

- [x] **5. Modern wire compression (`zstd`, `brotli`, `lz4`)** (`runtime/sl_compress.c`, `src/codegen/pkg_compress/`, `src/main.c`, `stdlib/http/encoding.sl`, `stdlib/httpc/httpc.sl`, `tests/compress_modern/`):
  Implemented one-shot and streaming encode/decode for Zstandard (`zstd`, `zstd_level`, `unzstd`, `zstd_writer`/`write`/`flush`/`finish`, `zstd_reader`/`read`/`reader_close`), Brotli (`brotli`, `brotli_level`, `unbrotli`, `brotli_writer`/`reader`), and LZ4 Frame (`lz4`, `lz4_level`, `unlz4`, `lz4_writer`/`reader`) with per-codec system-library link gating (`-lzstd`, `-lbrotlienc -lbrotlidec`, `-llz4`) and strict in-loop `max_out` decompression-bomb limits; wired `zstd` and `br` into `http.negotiate_encoding`, `http.compress_response`, and `httpc` automatic `Accept-Encoding: zstd, br, gzip, deflate` + transparent `Content-Encoding` decoding, with `tests/compress_modern`, CI deps, and `make docs`.

- [ ] **6. Streaming gRPC (`slangpackages/grpc`)**:
  Build server-streaming, client-streaming, and bidirectional-streaming gRPC over `stdlib/http2` trailers + `stdlib/protobuf` (extending existing unary gRPC), including `grpc-timeout` deadline propagation, `RST_STREAM` cancellation, and interop tests against Go `google.golang.org/grpc`.

- [ ] **7. QUIC and HTTP/3** (design note first, then `stdlib/`):
  Write a short design note evaluating wrapping a mature C library (`ngtcp2` or `quiche`) over `stdlib/net` UDP sockets + OpenSSL rather than hand-rolling congestion control and loss recovery; then implement QUIC transport and HTTP/3 client + server support.

- [ ] **8. Low-level networking completeness & network chaos/soak suite** (`runtime/sl_net.c`, `stress_test/`, `tests/`):
  Expose `shutdown(SHUT_WR)` half-close, `getsockname`/`getpeername`, Linux `recvmmsg`/`sendmmsg` batch UDP I/O, and Unix `SOCK_DGRAM` + `SCM_RIGHTS` FD passing; add long-running network chaos/soak tests (slowloris peers, abrupt `RST`s, half-closed sockets, DNS timeouts, `SIGTERM` graceful draining) proving zero FD leaks, zero wedged tasks, and flat RSS.

- [ ] **9. `zokor` dynamic-route RPS parity** (`dolphlabs/zokor` + `slang`):
  Close the remaining `~2.5–3.2 µs/req` overhead between plain `slang` (`287k` on `/users/42`, `273k` on `/echo`) and `zokor-min` (`236k` / `216k`) / `zokor` (`224k` / `205k`) so `zokor` beats Go Fiber (`268k` / `258k`) across all routes, then re-verify on a 16-vCPU Linux VPS and update benchmarks.
