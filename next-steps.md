# next steps

Active networking and ecosystem queue for `slang` and `zokor`, written `2026-12-04`.
Follow `AGENTS.md` on every item: one branch off an up-to-date `dev` per item, never stack PRs, prove fixes with failing-then-passing tests (`make test`), update docs (`make docs`) when public APIs change, and tick items here with the PR number (plus before/after measurements on hot-path or latency work) once merged to `dev`.

> **Already landed (`pprof`):** Built-in CPU/heap profiling and `SIGQUIT` live task dumps already shipped in commit `dffc40d1` (`runtime.task_dump()`, `runtime.cpu_profile(duration_ms)`, `runtime.heap_profile()`, and `runtime.pprof_text(path)` serving `/debug/pprof/`, `/debug/pprof/tasks`, `/debug/pprof/heap`, `/debug/pprof/cpu?ms=500`, and `/debug/pprof/stats`). Only optional follow-ups remain (binary `pprof.pb.gz` export for `go tool pprof` and a convenience route helper in `zokor`).

Work top to bottom:

- [ ] **1. `httpc` streaming bodies, ALPN HTTP/2 pooling, and proxy support** (`stdlib/httpc/httpc.sl`, `stdlib/http2/`, `docs/packages/httpc.md`):
  Add a streaming request/response body API so large payloads and SSE streams do not buffer entire bodies in memory via `read_body`; negotiate `h2` vs `http/1.1` automatically over TLS ALPN with multiplexed `http2` connection reuse; add `HTTP_PROXY` / `HTTPS_PROXY` / `NO_PROXY` and HTTP `CONNECT` tunneling; add tests and run `make docs`.

- [ ] **2. Non-blocking `stdlib/dns` + Happy Eyeballs (RFC 8305) inside `net.dial` and `tls_dial`** (`runtime/sl_net.c`, `runtime/sl_tls.c`, `stdlib/dns/`, `stdlib/httpc/`):
  Replace blocking `getaddrinfo()` resolver-thread calls on standard dials with deadline-cancellable `stdlib/dns` resolution (TTL + negative cache, UDP/TCP fallback, RFC 8305 Happy Eyeballs IPv4/IPv6 racing), keeping a clean fallback for `/etc/hosts` and OS nsswitch edge cases. Measure dial timeout cancellation and dual-stack tail latency before/after.

- [ ] **3. Unified HTTP/1.1 + HTTP/2 TLS server (ALPN auto-dispatch) & streaming reverse proxy** (`stdlib/http/`, `stdlib/http2/`):
  Provide a single TLS server listener that selects `h2` or `http/1.1` automatically via ALPN and dispatches into one handler interface; add a streaming reverse-proxy helper with hop-by-hop header stripping, `X-Forwarded-*` headers, upstream connection pooling, and backpressure.

- [ ] **4. Production TLS hardening** (`runtime/sl_tls.c`, `src/codegen/pkg_net/`, `stdlib/acme/`, `docs/packages/net.md`, `docs/limitations/index.md`):
  Enable and expose TLS session cache / ticket resumption for both client and server (without weakening mTLS peer verification), zero-downtime certificate hot-reload for `stdlib/acme` renewals, OCSP stapling, and explicit minimum TLS version / cipher configuration.

- [ ] **5. Modern wire compression (`zstd`, `brotli`, `lz4`)** (`runtime/sl_compress.c`, `src/codegen/pkg_compress/`, `stdlib/http/`, `stdlib/httpc/`):
  Implement streaming encode/decode with bounded decompression memory limits, and wire `zstd` and `br` into `http` / `httpc` `Accept-Encoding` and `Content-Encoding` negotiation.

- [ ] **6. Streaming gRPC (`slangpackages/grpc`)**:
  Build server-streaming, client-streaming, and bidirectional-streaming gRPC over `stdlib/http2` trailers + `stdlib/protobuf` (extending existing unary gRPC), including `grpc-timeout` deadline propagation, `RST_STREAM` cancellation, and interop tests against Go `google.golang.org/grpc`.

- [ ] **7. QUIC and HTTP/3** (design note first, then `stdlib/`):
  Write a short design note evaluating wrapping a mature C library (`ngtcp2` or `quiche`) over `stdlib/net` UDP sockets + OpenSSL rather than hand-rolling congestion control and loss recovery; then implement QUIC transport and HTTP/3 client + server support.

- [ ] **8. Low-level networking completeness & network chaos/soak suite** (`runtime/sl_net.c`, `stress_test/`, `tests/`):
  Expose `shutdown(SHUT_WR)` half-close, `getsockname`/`getpeername`, Linux `recvmmsg`/`sendmmsg` batch UDP I/O, and Unix `SOCK_DGRAM` + `SCM_RIGHTS` FD passing; add long-running network chaos/soak tests (slowloris peers, abrupt `RST`s, half-closed sockets, DNS timeouts, `SIGTERM` graceful draining) proving zero FD leaks, zero wedged tasks, and flat RSS.

- [ ] **9. `zokor` dynamic-route RPS parity** (`dolphlabs/zokor` + `slang`):
  Close the remaining `~2.5–3.2 µs/req` overhead between plain `slang` (`287k` on `/users/42`, `273k` on `/echo`) and `zokor-min` (`236k` / `216k`) / `zokor` (`224k` / `205k`) so `zokor` beats Go Fiber (`268k` / `258k`) across all routes, then re-verify on a 16-vCPU Linux VPS and update benchmarks.
