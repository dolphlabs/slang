# Benchmarks

> Every cross-language run, including the ones slang loses.

slang is measured against C, Go, Rust, C#, Java, Python, Bun and
Node.js by [`bench/suite`](https://github.com/dolphlabs/slang/tree/dev/bench/suite):
the same SQL, the same response contracts, the same dataset, and a
conformance gate that runs before anything is timed, so a language that
fails to build or fails conformance is reported as failed, not
measured -- a number here means the implementation actually did the
work. Two tiers: **light** (raw HTTP connection handling, CPU +
allocation throughput) and **heavy** (a Postgres-backed JSON API and a
big-data batch job), full contract in
[`bench/SPEC.md`](https://github.com/dolphlabs/slang/blob/dev/bench/SPEC.md).

The full record below is reproduced verbatim from `bench/RESULTS.md`,
including the runs where slang loses and the runs that are only
partial. **RPS alone is not a win**: a result worth trusting needs
throughput considered alongside tail latency and memory together, on a
dedicated host at the scale the SPEC calls for -- not whichever single
number happens to flatter one runtime.

# Cross-language suite — results

Runs are recorded here, newest first. They ran on different hosts, so
compare languages **within** a run, never one run's numbers against
another's. The two 2026-12-22 runs are the first under reference counting
(the tracing collector was removed on 2026-12-16); every run below them
measured the collector.

# Run 2026-12-22: full suite under reference counting (16 vCPU)

The suite of [`bench/SPEC.md`](SPEC.md) at full scale, slang against Go and
Rust (Java, C# and Node.js are no longer in the suite; Bun, Python and C
are in it but were not run). Every language passed conformance and the
batch output check; no server died; no errors in any measurement.

**Read the host first.** The host check failed in the fast direction: Rust
`compute` took 800 ms against the CCX33 reference's 1,577 ms, so the run
used `HOST_CHECK=warn` and `summary.md` marks it **not comparable with other
hosts**. It is a new baseline: earlier runs measured the collector anyway.
CPU steal over the run was 0.0%.

## Machine

| field | value |
|---|---|
| date (UTC) | 2026-12-21 22:20–22:54 |
| host | Hetzner Cloud, Helsinki (`ubuntu-64gb-hel1-1`) |
| OS / kernel | Ubuntu 26.04.1 LTS, `7.0.0-48-generic` |
| CPU | AMD EPYC-Milan, 16 vCPU = 8 cores × 2 threads, KVM |
| RAM | 61 GiB |
| CPU split | server `0-7` (`WORKERS=8`), load generator `8-11`, Postgres `12-15` |
| rounds | 3, medians shown |
| durations | `HTTP_DUR=15s`, `API_DUR=20s`, `WARMUP=10s` |
| dataset | 1M users / 20M orders; batch **100M rows** / 5M users |
| postgres | 18.7 (26.04 ships no 16) |
| gcc / go / rustc | 15.2.0 / go1.24.1 / 1.95.0 |
| wrk / wrk2 | 4.1.0 / 4.0.0 (`giltene/wrk2@44a94c1`) |
| commit measured | `be8f2341`: `main` at #764 (`7191058c`) plus #767 (the cycle-collector fix) and this branch's bench changes |

Everything the run wrote (`env.json`, `correctness.json`, `runs.jsonl`,
`results.json`, `summary.md`, the run log and each sample's raw output) is
in [`bench/results/20261221T222051Z-ubuntu-64gb-hel1-1/`](results/20261221T222051Z-ubuntu-64gb-hel1-1/).

## What this run shows

- **slang is ahead of Go in throughput on every workload**, and uses less
  memory on every one: the API mix at 512 connections serves 80,660 req/s against
  Go's 68,396 in 90 MB against 198 MB.
- **Against Rust it splits.** Point reads: slang 122,166 / 120,777 req/s to
  Rust's 120,271 / 119,901, at lower p99. Mix: Rust leads by 3-6%
  (85,278 vs 80,660 at 512). Quote (JSON in and out, no database): Rust
  leads by about 14% in throughput, slang has the lower p99 at 512
  connections (39 ms vs 50 ms; Go 186 ms).
- **Batch** (100M-row CSV aggregate): Rust 4.35 s, slang 4.86 s, Go 9.62 s;
  slang peaks at 1.7 GB against 5.4 GB for both others.
- **Compute:** Rust 803 ms, slang 902 ms, Go 957 ms.
- **`http-static` is load-generator bound** (all three ~60k req/s on 4
  load-generator cores), so it ranks nothing. It does show cost: slang
  used ~5.1 server cores for that rate against Rust's 2.6 and Go's 3.0.

## `api`

| scenario | conns | slang req/s | go req/s | rust req/s | slang p99 ms | go p99 ms | rust p99 ms | slang RSS MB | go RSS MB | rust RSS MB |
|---|---|---|---|---|---|---|---|---|---|---|
| mix | 64 | 77,539 | 61,828 | 79,844 | 2.45 | 3.31 | 2.36 | 34.0 | 74.4 | 105.9 |
| mix | 512 | 80,660 | 68,396 | 85,278 | 9.78 | 12.76 | 9.00 | 90.4 | 197.9 | 139.1 |
| point | 64 | 120,777 | 103,073 | 119,901 | 0.97 | 1.16 | 1.10 | 72.5 | 197.1 | 118.9 |
| point | 512 | 122,166 | 101,923 | 120,271 | 4.97 | 6.54 | 5.70 | 64.0 | 88.8 | 49.7 |
| quote | 64 | 18,509 | 15,386 | 21,062 | 7.04 | 25.42 | 6.39 | 66.6 | 105.9 | 79.5 |
| quote | 512 | 18,165 | 17,132 | 20,681 | 38.96 | 186.01 | 50.28 | 102.2 | 293.9 | 154.0 |

At a fixed rate (wrk2, `mix`), all three hold the rate; p99.9 at 10,000/s is
slang 2.70 ms, Go 2.60, Rust 3.10, and at 2,000/s slang 2.95, Go 3.38, Rust
3.19. Peak RSS at 2,000/s: slang 103 MB, Rust 126 MB, Go 245 MB.

## `batch`, `compute`, `http-static`

| workload | slang | go | rust |
|---|---|---|---|
| batch wall s / peak RSS MB | 4.86 / 1,665 | 9.62 / 5,440 | 4.35 / 5,404 |
| compute wall ms / peak RSS MB | 902 / 7.8 | 957 / 8.7 | 803 / 12.9 |
| http-static c=200 req/s / server cores | 59,972 / 5.09 | 59,446 / 2.95 | 59,845 / 2.60 |

## Changes made to run on this host

- `HOST_CHECK=warn`, for the reason above.
- Postgres 18 (Ubuntu 26.04 has no 16).

# Run 2026-12-22: HTTP server & framework throughput and tail latency (16 vCPU)

The 2026-12-04 HTTP run repeated under reference counting, same host type,
same harness and parameters: six servers, three routes (`GET /`,
`GET /users/42`, `POST /echo`), 50 and 256 keep-alive connections, measured
by `bench/latgen` (every request timed).

## Machine

| field | value |
|---|---|
| date (UTC) | 2026-12-21 23:04–23:18 |
| host | Hetzner Cloud, Helsinki (`ubuntu-64gb-hel1-1`), the suite's host, Postgres stopped |
| CPU split | server `0,2,4,6` (4 physical cores, `SLANG_WORKERS=4` / `GOMAXPROCS=4` / `TOKIO_WORKER_THREADS=4`), load generator `8-15` |
| rounds | 3 (server order rotated each round, reversed on even rounds), medians shown |
| durations | `WARM=2s`, `DUR=5s` per sample (108 samples, 0 errors or bad statuses) |
| slang / zokor | commit `be8f2341` (as above) / zokor `5e1e6df` (v0.3.3 + 1) |
| go / Fiber | go1.24.1, `gofiber/fiber/v2 v2.52.15` |
| rustc / Axum | 1.95.0, `axum v0.7.9` / `tokio v1.55.0` |

Raw TSV, log, runner and the Axum source with its lockfile are in
[`bench/results/20261222-hel1-16vcpu-http/`](results/20261222-hel1-16vcpu-http/).

## What this run shows

- **Plain slang leads every route at both concurrencies**: 381k-423k req/s
  on `GET /`, 379k-415k on `/users/42`, 375k-407k on `POST /echo`, against
  Axum's 372k-401k / 364k-390k / 358k-389k and Fiber's 340k-381k.
  Go `net/http` is last at 227k-274k.
- **zokor**: on `GET /` it is the fastest server of the run (388k / 430k).
  On the routes that do work (a path parameter, a JSON body) it is behind
  Axum by 4.7-7.6%; against Fiber it is ahead on `POST /echo` (341k vs
  333k, 359k vs 339k) and behind on `/users/42` (342k vs 352k, 365k vs
  368k). `zokor-min` (no security headers) closes about a third of the gap
  to plain slang.
- **Tail latency at 256 connections**: Axum has the lowest p99.9
  (1.46-1.77 ms); slang's p99 matches Axum's (1.09-1.13 ms vs 1.11-1.32)
  but its p99.9 is 3.5-3.8 ms for plain slang and 2.4-3.6 ms for zokor;
  Fiber 2.2-7.0 ms; `net/http` 5.3-6.6 ms.
- **Memory**: plain slang peaks at 3-6 MiB, Axum 5-9, zokor 8-12, Fiber
  9-19, `net/http` 14-19.
- Server CPU utilisation was 0.90-1.00 and the client's 0.63-0.89 on every
  sample: server-bound throughout.

## Medians

| route | conns | plain | zokor | zokor-min | net/http | Fiber | Axum |
|---|---|---|---|---|---|---|---|
| `GET /` req/s | 50 | 381,194 | 388,252 | 382,769 | 274,167 | 340,426 | 371,740 |
| `GET /` req/s | 256 | 422,920 | 429,850 | 423,752 | 267,853 | 380,953 | 401,129 |
| `/users/42` req/s | 50 | 379,336 | 342,113 | 353,558 | 270,275 | 351,848 | 363,759 |
| `/users/42` req/s | 256 | 415,066 | 364,528 | 381,757 | 259,990 | 368,489 | 389,929 |
| `POST /echo` req/s | 50 | 374,514 | 340,742 | 350,076 | 239,722 | 332,805 | 357,700 |
| `POST /echo` req/s | 256 | 406,953 | 359,215 | 375,850 | 227,150 | 339,074 | 388,600 |
| `GET /` p99.9 ms | 256 | 3.773 | 3.565 | 3.714 | 5.510 | 2.243 | 1.457 |
| `/users/42` p99.9 ms | 256 | 3.814 | 2.386 | 2.613 | 5.320 | 5.814 | 1.514 |
| `POST /echo` p99.9 ms | 256 | 3.463 | 2.668 | 2.653 | 6.580 | 7.013 | 1.773 |


# Run 2026-12-04: HTTP server & framework throughput and tail latency (16 vCPU)

Directly follows up on the 2026-11-23 caveat where `http-static` hit
`wrk`'s 1-core ceiling (~19k req/s) and left static and HTTP framework
throughput unmeasured. This run uses a 16-vCPU host with disjoint
physical-core isolation and `slang`'s exact keep-alive load generator
([`bench/latgen`](https://github.com/dolphlabs/slang/tree/dev/bench/latgen),
which records every request rather than sampling) across six real HTTP
servers on three routes (`GET /`, `GET /users/42`, `POST /echo`) at 50
and 256 concurrent connections:

- **`plain slang`** (`zokor/bench/vs-slang/plain`): stdlib `http` + `json`, routing by hand.
- **`zokor`** (`zokor/bench/vs-go/zokor-server`, `v0.3.2`): framework defaults with logging off (adds the five default security headers).
- **`zokor-min`** (`BENCH_MINIMAL=1`): `zokor` with security headers disabled so wire bytes match `plain slang`.
- **`Go net/http`** (`zokor/bench/vs-go/go-net-http`): Go stdlib HTTP server.
- **`Go Fiber`** (`zokor/bench/vs-go/go-fiber`): Fiber v2 (`fasthttp`).
- **`Rust Axum`** (`bench/results/20261204-hel1-16vcpu-http/rust-axum`): Axum 0.7 / Tokio matching the exact three endpoints.

C# is not in this run (per its repeated harness/startup failures on this OS in earlier runs).

## Machine

| field | value |
|---|---|
| date (UTC) | 2026-12-04 12:29–12:42 |
| host | Hetzner Cloud, Helsinki (`ubuntu-64gb-hel1-1`) |
| OS / kernel | Ubuntu 26, `7.0.0-44-generic` |
| CPU | AMD EPYC-Milan, 16 vCPU = 8 cores × 2 threads, KVM |
| RAM | 61 GiB, no swap |
| CPU split | server `0,2,4,6` (4 dedicated physical cores, `WORKERS=4` / `GOMAXPROCS=4` / `TOKIO_WORKER_THREADS=4`), load generator `8,9,10,11,12,13,14,15` (8 disjoint vCPUs) |
| load generator | `bench/latgen` (exact per-request timing) |
| rounds | 3 (server order rotated each round, reversed on even rounds), medians shown |
| durations | `WARM=2s`, `DUR=5s` per sample (108 samples total, 0 timeouts/errors/bad statuses) |
| slang / zokor | `slangc 0.3.2` (`7bb094e`), `zokor 0.3.2` (`9b1c32a`) |
| gcc | 15.2.0 (`Ubuntu 15.2.0-16ubuntu1`) |
| go / Fiber | `go1.26.8 linux/amd64`, `github.com/gofiber/fiber/v2 v2.52.15` |
| rustc / Axum | `1.93.1`, `axum v0.7.9` / `tokio v1.54.1` |

Raw TSV, full run log, runner script, and the Rust Axum server source are in
[`bench/results/20261204-hel1-16vcpu-http/`](https://github.com/dolphlabs/slang/tree/dev/bench/results/20261204-hel1-16vcpu-http).

## What this run shows

- **Every run was genuinely server-bound.** Across all 108 samples, server
  CPU utilization stayed at `0.89–1.00` while the 8-vCPU `latgen` client
  stayed at `0.48–0.71` (`client_util`), with zero timeouts, zero socket
  errors, and zero non-200 responses.
- **Tail latency beats both Go servers everywhere.** Across every route
  and both concurrencies (`c=50` and `c=256`), `plain slang`, `zokor`, and
  `zokor-min` all beat both Go Fiber and Go `net/http` on `p99` and
  `p99.9`. At 256 connections: `zokor` sits at `1.39–2.07 ms` p99 and
  `2.42–3.26 ms` p99.9, vs Fiber at `2.67–3.60 ms` p99 and `5.19–6.54 ms`
  p99.9, and `net/http` at `4.76–5.74 ms` p99 and `6.79–8.79 ms` p99.9.
- **Static route (`GET /`): `zokor` matches Rust Axum and beats Fiber.**
  At `c=256`, `zokor-min` (`319,133 req/s`) and `zokor` (`318,797 req/s`)
  match `Axum` (`318,553 req/s`) and beat `Fiber` (`281,569 req/s`, +13%)
  and `net/http` (`201,988 req/s`, +58%). At `c=50`, `zokor` leads every
  server at `291,456 req/s`.
- **Dynamic routes (`GET /users/42`, `POST /echo`): `plain slang` beats
  Go Fiber; `zokor` trades some RPS for framework features.** At `c=256`,
  `plain slang` reaches `287,197 req/s` on `/users/42` and `273,064 req/s`
  on `/echo`, ahead of `Fiber` (`267,550` / `248,786`) and trailing only
  `Rust Axum` (`303,354` / `315,644`). `zokor` (`223,698` / `208,702`) and
  `zokor-min` (`235,525` / `215,967`) sit behind Fiber on dynamic RPS due
  to ~2.5–3.2 µs/req of framework overhead in `zokor`'s dynamic routing
  and JSON DTO path, while still delivering ~1.7–2× tighter p99/p99.9
  than Fiber and ~30–35% lower RSS.
- **Memory remains lower than Go across the board.** Up to 256 connections,
  `plain slang` peaks at `5–8 MiB`, `zokor` / `zokor-min` at `9–14 MiB`,
  `Rust Axum` at `6–12 MiB`, `Go Fiber` at `9–20 MiB`, and `Go net/http`
  at `15–20 MiB`.
- **Caveats.** Loopback on one host (`server` and `latgen` pinned to
  disjoint physical cores), no database, no TLS, and request logging
  disabled cleanly on every framework (`Fiber`'s logger is opt-in;
  `zokor v0.3.2` disables access logs and request IDs by default). `zokor`
  with its default five security headers is always shown next to `zokor-min`.

## Results (`bench/latgen`, medians of 3)

### `GET /` (static)

| conns | server | req/s | p50 ms | p99 ms | p99.9 ms | max ms | peak RSS MiB | CPU µs/req | util | cutil |
|---:|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| 50 | `plain slang` | 281,630 | 0.172 | 0.387 | 0.704 | 6.7 | 5 | 12.93 | 0.91 | 0.65 |
| 50 | `zokor` | 291,456 | 0.167 | 0.387 | 0.716 | 5.4 | 10 | 12.36 | 0.90 | 0.67 |
| 50 | `zokor-min` | 290,304 | 0.167 | 0.384 | 0.706 | 6.0 | 9 | 12.40 | 0.90 | 0.66 |
| 50 | `Go net/http` | 213,030 | 0.193 | 1.003 | 1.579 | 6.3 | 15 | 17.90 | 0.95 | 0.56 |
| 50 | `Go Fiber` | 269,099 | 0.160 | 0.517 | 2.166 | 5.2 | 9 | 13.64 | 0.92 | 0.64 |
| 50 | `Rust Axum` | 270,174 | 0.180 | 0.347 | 0.590 | 4.2 | 6 | 13.24 | 0.90 | 0.62 |
| 256 | `plain slang` | 308,246 | 0.818 | 1.358 | 2.553 | 17.5 | 8 | 12.38 | 0.95 | 0.68 |
| 256 | `zokor` | 318,797 | 0.780 | 1.389 | 2.419 | 18.3 | 12 | 12.10 | 0.97 | 0.71 |
| 256 | `zokor-min` | 319,133 | 0.772 | 1.428 | 2.335 | 11.4 | 12 | 12.11 | 0.96 | 0.70 |
| 256 | `Go net/http` | 201,988 | 1.042 | 4.772 | 6.806 | 14.3 | 19 | 19.00 | 0.96 | 0.54 |
| 256 | `Go Fiber` | 281,569 | 0.799 | 2.672 | 5.190 | 11.4 | 14 | 13.52 | 0.95 | 0.66 |
| 256 | `Rust Axum` | 318,553 | 0.787 | 1.584 | 1.988 | 11.5 | 11 | 12.48 | 0.99 | 0.70 |

### `GET /users/42` (path param + JSON encode)

| conns | server | req/s | p50 ms | p99 ms | p99.9 ms | max ms | peak RSS MiB | CPU µs/req | util | cutil |
|---:|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| 50 | `plain slang` | 272,279 | 0.177 | 0.413 | 0.745 | 5.3 | 5 | 13.40 | 0.91 | 0.63 |
| 50 | `zokor` | 240,216 | 0.196 | 0.521 | 1.291 | 5.8 | 10 | 15.46 | 0.93 | 0.60 |
| 50 | `zokor-min` | 248,277 | 0.190 | 0.499 | 1.045 | 5.6 | 10 | 14.84 | 0.92 | 0.60 |
| 50 | `Go net/http` | 205,121 | 0.198 | 1.055 | 1.678 | 5.2 | 15 | 18.64 | 0.95 | 0.55 |
| 50 | `Go Fiber` | 260,179 | 0.166 | 0.540 | 2.428 | 6.3 | 15 | 14.16 | 0.93 | 0.62 |
| 50 | `Rust Axum` | 260,593 | 0.189 | 0.358 | 0.633 | 3.9 | 6 | 13.96 | 0.91 | 0.61 |
| 256 | `plain slang` | 287,197 | 0.882 | 1.413 | 2.421 | 10.8 | 8 | 13.15 | 0.94 | 0.65 |
| 256 | `zokor` | 223,698 | 1.144 | 1.790 | 2.841 | 9.4 | 13 | 16.54 | 0.92 | 0.57 |
| 256 | `zokor-min` | 235,525 | 1.095 | 1.848 | 3.067 | 19.1 | 13 | 15.66 | 0.92 | 0.58 |
| 256 | `Go net/http` | 197,033 | 1.082 | 4.762 | 6.793 | 11.8 | 19 | 19.50 | 0.96 | 0.53 |
| 256 | `Go Fiber` | 267,550 | 0.828 | 3.601 | 5.657 | 10.4 | 19 | 13.95 | 0.93 | 0.64 |
| 256 | `Rust Axum` | 303,354 | 0.829 | 1.676 | 2.190 | 7.5 | 11 | 13.12 | 1.00 | 0.68 |

### `POST /echo` (JSON decode + JSON encode)

| conns | server | req/s | p50 ms | p99 ms | p99.9 ms | max ms | peak RSS MiB | CPU µs/req | util | cutil |
|---:|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| 50 | `plain slang` | 264,871 | 0.181 | 0.430 | 0.770 | 4.9 | 6 | 13.86 | 0.92 | 0.63 |
| 50 | `zokor` | 228,220 | 0.204 | 0.563 | 1.470 | 6.3 | 10 | 16.25 | 0.93 | 0.59 |
| 50 | `zokor-min` | 235,623 | 0.198 | 0.534 | 1.369 | 5.5 | 10 | 15.73 | 0.92 | 0.58 |
| 50 | `Go net/http` | 181,647 | 0.215 | 1.244 | 1.941 | 7.2 | 16 | 20.76 | 0.94 | 0.50 |
| 50 | `Go Fiber` | 240,269 | 0.179 | 0.613 | 2.295 | 6.4 | 15 | 15.71 | 0.94 | 0.60 |
| 50 | `Rust Axum` | 263,186 | 0.188 | 0.359 | 0.542 | 4.0 | 6 | 14.40 | 0.95 | 0.62 |
| 256 | `plain slang` | 273,064 | 0.926 | 1.430 | 2.515 | 9.3 | 8 | 13.71 | 0.93 | 0.63 |
| 256 | `zokor` | 208,702 | 1.224 | 2.074 | 3.262 | 12.8 | 13 | 17.51 | 0.91 | 0.55 |
| 256 | `zokor-min` | 215,967 | 1.183 | 1.936 | 3.092 | 12.0 | 14 | 16.92 | 0.91 | 0.55 |
| 256 | `Go net/http` | 168,578 | 1.215 | 5.742 | 8.792 | 17.1 | 19 | 22.49 | 0.95 | 0.48 |
| 256 | `Go Fiber` | 248,786 | 0.897 | 3.188 | 6.537 | 14.5 | 20 | 15.49 | 0.96 | 0.61 |
| 256 | `Rust Axum` | 315,644 | 0.766 | 1.675 | 2.295 | 8.4 | 12 | 12.62 | 1.00 | 0.70 |

# Run 2026-11-23: full suite, both tiers

The first run of the whole suite defined in
[`bench/SPEC.md`](https://github.com/dolphlabs/slang/blob/dev/bench/SPEC.md):
the light tier (`http-static`, `compute`) and the heavy tier (a
Postgres-backed JSON API, `api`, and a CSV aggregate, `batch`). Every
language passed the conformance gate (`bench/suite/lib/conformance.py`)
and the batch output check before anything was timed; no server died.

**Languages: slang, Go, Rust, Java, Bun, Node.js.** C# built but failed
`api` conformance and its `http-static` server did not start on this host,
so it was left out of the run rather than measured broken. C and Python
were not run.

**Read the host first.** A shared-vCPU cloud VM with 4 vCPUs, which are
2 physical cores with 2 hyperthreads each. The suite's default split gives
the server under test CPUs 0-1 (**one physical core**), the load generator
CPU 2 and Postgres CPU 3, so those two share the other core. That is a
quarter of the host `bench/CURSOR.md` asks for, and the run's own host
check says so: Rust `compute` took 3,220 ms against the reference host's
1,577 ms, so `summary.md` marks the run **not comparable with other
hosts**. CPU steal over the run was 0.0%.

## Machine

| field | value |
|---|---|
| date (UTC) | 2026-11-23 15:43–16:53 |
| host | Hetzner Cloud, Helsinki, shared vCPU |
| OS / kernel | Ubuntu 26.04.1 LTS, `7.0.0-43-generic` |
| CPU | AMD EPYC-Milan, 4 vCPU = 2 cores × 2 threads, KVM |
| RAM | 15 GiB |
| CPU split | server `0-1` (`WORKERS=2`), load generator `2`, Postgres `3` |
| rounds | 3, medians shown |
| durations | `HTTP_DUR=15s`, `API_DUR=20s`, `WARMUP=10s` |
| dataset | 1M users / 20M orders; batch **50M rows** / 2.5M users |
| postgres | 18.6 (26.04 ships no 16) |
| go | go1.24.1 |
| rustc | 1.95.0 |
| java | OpenJDK 21.0.13.1 |
| bun / node | 1.2.5 / v22.14.0 |
| wrk / wrk2 | 4.1.0 / 4.0.0 (`giltene/wrk2@44a94c1`) |
| commit measured | `c78f020c36dceeff8aa1c47e81622660821b01cc` |

Batch ran at half the specified 100M rows: 16 GB cannot hold Postgres's
4 GB of shared buffers and Java's `-Xmx12g` at once, and `bench/CURSOR.md`
names 50M as the fallback. Run id `20261123-hel1-4vcpu`; `env.json`,
`results.json`, `summary.md`, `run.log` and every raw wrk log are in
[`bench/results/20261123-hel1-4vcpu/`](https://github.com/dolphlabs/slang/tree/dev/bench/results/20261123-hel1-4vcpu).

## What this run shows

- **JSON with no database (`api/quote`) is the cleanest signal**, with
  round-to-round spread of 3-8%: slang 5,592 req/s at 64 connections,
  Rust 5,183, Go 4,035, Bun 3,914, Java 3,601, Node 2,850. slang and Rust
  are level within noise; both are 24-38% ahead of Go.
- **Postgres-backed reads (`api/point`, `api/mix`) are database-bound.**
  Postgres sat at 0.94-0.97 of its one core in every run but Node's, and
  rounds spread 17-39%, round 1 usually lowest. slang has the highest
  median in all four, but slang, Java, Go and Rust are within that spread
  of each other: read them as one tier, with Bun behind and Node clearly
  last.
- **At a fixed rate (wrk2), every language but Node holds the target** of
  2,000 and 10,000 req/s; at 10,000/s slang's p99 is 3.61 ms, Rust's 3.73,
  Go's 7.98. Node falls behind at 10,000/s (6,399 served, multi-second
  latency).
- **Batch: slang is 13% slower than Go and uses a fifth of the memory**
  (9.6 s and 433 MB against Go's 8.5 s and 2.1 GB). Rust is fastest at
  5.0 s. Spread 1-3% (Rust 10%).
- **Memory is consistent everywhere**: slang's peak RSS is the lowest or
  second lowest in every workload, beside Rust and Go; Java sits at
  700 MB+ in the API.
- **`http-static` measured the load generator, not the servers.** One CPU
  of wrk tops out near 19,000 req/s; every server but Node lands within
  that band while using 1.1-1.5 of its 2 CPUs. Only the memory column
  separates them there.

## `api`

Median of 3 rounds, sorted by req/s. `CPU cores` is the server's,
`DB CPU` Postgres's (one core available).

### `quote` — JSON in and out, no database

| lang | conns | req/s | p50 ms | p99 ms | peak RSS MB | CPU cores |
|---|---:|---:|---:|---:|---:|---:|
| slang | 64 | 5,592 | 11.21 | 27.79 | 38.2 | 1.89 |
| rust | 64 | 5,183 | 12.77 | 19.99 | 48.0 | 1.98 |
| go | 64 | 4,035 | 15.57 | 38.08 | 90.7 | 1.97 |
| bun | 64 | 3,914 | 18.05 | 27.18 | 312.7 | 1.98 |
| java | 64 | 3,601 | 17.00 | 34.76 | 713.2 | 1.97 |
| node | 64 | 2,850 | 21.62 | 43.88 | 366.2 | 1.98 |
| slang | 512 | 5,273 | 97.75 | 206.62 | 89.0 | 1.88 |
| rust | 512 | 5,135 | 93.50 | 146.89 | 117.1 | 1.98 |
| go | 512 | 4,519 | 116.68 | 232.23 | 245.6 | 1.97 |
| bun | 512 | 4,089 | 124.73 | 133.05 | 329.9 | 1.98 |
| java | 512 | 3,631 | 139.68 | 158.91 | 750.8 | 1.97 |
| node | 512 | 2,769 | 141.05 | 6,270.00 | 366.8 | 1.98 |

Node had 0.20% errors at 512 connections; every other row had none.

### `point` — one indexed row per request

| lang | conns | req/s | p50 ms | p99 ms | peak RSS MB | CPU cores | DB CPU |
|---|---:|---:|---:|---:|---:|---:|---:|
| slang | 64 | 38,043 | 1.66 | 3.21 | 83.2 | 1.68 | 0.96 |
| java | 64 | 33,288 | 1.88 | 3.82 | 724.7 | 1.00 | 0.96 |
| go | 64 | 31,896 | 1.96 | 3.89 | 191.0 | 1.31 | 0.96 |
| rust | 64 | 31,564 | 1.84 | 4.49 | 61.0 | 0.96 | 0.97 |
| bun | 64 | 28,383 | 2.18 | 4.95 | 272.9 | 1.39 | 0.96 |
| node | 64 | 16,117 | 3.53 | 9.92 | 354.4 | 1.98 | 0.42 |
| slang | 512 | 38,065 | 13.39 | 15.93 | 37.4 | 1.85 | 0.97 |
| java | 512 | 35,367 | 14.28 | 17.62 | 719.6 | 1.37 | 0.97 |
| go | 512 | 31,672 | 15.95 | 21.86 | 85.8 | 1.26 | 0.97 |
| rust | 512 | 28,769 | 15.20 | 33.21 | 33.0 | 1.09 | 0.97 |
| bun | 512 | 28,154 | 17.66 | 39.47 | 290.5 | 1.55 | 0.97 |
| node | 512 | 14,818 | 33.58 | 314.38 | 356.1 | 1.98 | 0.29 |

### `mix` — 50% user by id, 15% order lists, 10% summaries, 10% new orders, 15% quotes

| lang | conns | req/s | p50 ms | p99 ms | peak RSS MB | CPU cores | DB CPU |
|---|---:|---:|---:|---:|---:|---:|---:|
| slang | 64 | 18,093 | 3.05 | 12.48 | 34.1 | 1.67 | 0.97 |
| go | 64 | 16,179 | 3.76 | 11.59 | 62.4 | 1.60 | 0.94 |
| rust | 64 | 13,565 | 4.10 | 43.13 | 40.8 | 1.13 | 0.97 |
| java | 64 | 12,269 | 4.62 | 26.28 | 751.7 | 1.22 | 0.97 |
| bun | 64 | 11,857 | 4.98 | 16.27 | 286.2 | 1.79 | 0.96 |
| node | 64 | 10,225 | 6.02 | 16.70 | 328.3 | 1.97 | 0.66 |
| slang | 512 | 19,730 | 29.06 | 39.97 | 87.7 | 1.89 | 0.97 |
| go | 512 | 17,716 | 31.89 | 44.70 | 189.9 | 1.71 | 0.94 |
| rust | 512 | 14,606 | 38.90 | 55.70 | 77.1 | 1.33 | 0.97 |
| java | 512 | 13,141 | 43.50 | 69.71 | 728.9 | 1.45 | 0.95 |
| bun | 512 | 12,575 | 44.41 | 71.87 | 301.0 | 1.94 | 0.93 |
| node | 512 | 9,433 | 53.31 | 1,170.00 | 354.6 | 1.98 | 0.49 |

### `mix` at a fixed rate (wrk2, 256 connections)

| lang | target | served | p50 ms | p99 ms | p99.9 ms | peak RSS MB |
|---|---:|---:|---:|---:|---:|---:|
| slang | 10,000 | 9,686 | 1.41 | 3.61 | 5.54 | 61.8 |
| rust | 10,000 | 9,686 | 1.55 | 3.73 | 4.68 | 52.3 |
| java | 10,000 | 9,686 | 1.57 | 4.50 | 6.24 | 692.6 |
| bun | 10,000 | 9,686 | 1.65 | 5.20 | 7.39 | 244.0 |
| go | 10,000 | 9,686 | 1.59 | 7.98 | 11.95 | 127.1 |
| node | 10,000 | 6,399 | 4,920 | 6,710 | 6,950 | 361.0 |
| slang | 2,000 | 1,942 | 0.94 | 2.24 | 3.72 | 82.6 |
| go | 2,000 | 1,942 | 0.97 | 2.12 | 3.37 | 232.7 |
| java | 2,000 | 1,942 | 0.96 | 2.18 | 3.52 | 712.6 |
| bun | 2,000 | 1,942 | 0.99 | 2.34 | 3.82 | 291.6 |
| rust | 2,000 | 1,942 | 1.02 | 2.16 | 3.18 | 92.6 |
| node | 2,000 | 1,942 | 1.24 | 5.96 | 10.02 | 366.8 |

`served` is requests over the whole 20 s, wrk2's start-up calibration
included, which is why a target of 10,000 reads 9,686.

## `batch` — 50M-row CSV aggregate

| lang | wall s | peak RSS MB | CPU s | output agrees |
|---|---:|---:|---:|---|
| rust | 5.01 | 2,110.6 | 9.7 | yes |
| java | 6.98 | 2,453.1 | 13.6 | yes |
| go | 8.52 | 2,098.7 | 16.4 | yes |
| slang | 9.60 | 433.0 | 18.7 | yes |
| node | 22.20 | 1,177.7 | 42.2 | yes |
| bun | 25.23 | 2,379.1 | 48.2 | yes |

## `compute`

| lang | wall ms | tasks/s | peak RSS MB | CPU s |
|---|---:|---:|---:|---:|
| node | 3,237 | 308 | 81.7 | 6.5 |
| rust | 3,247 | 307 | 13.2 | 6.1 |
| bun | 3,408 | 293 | 93.7 | 6.5 |
| java | 3,428 | 291 | 104.7 | 6.8 |
| slang | 3,709 | 269 | 8.7 | 7.3 |
| go | 3,921 | 255 | 8.2 | 7.7 |

## `http-static` (load-generator bound)

| lang | conns | req/s | p50 ms | p99 ms | peak RSS MB | CPU cores |
|---|---:|---:|---:|---:|---:|---:|
| rust | 50 | 19,405 | 0.51 | 1.88 | 3.6 | 1.14 |
| bun | 50 | 19,351 | 0.52 | 2.00 | 142.2 | 0.75 |
| slang | 50 | 19,220 | 0.48 | 1.82 | 3.0 | 1.51 |
| go | 50 | 18,844 | 0.53 | 1.96 | 9.8 | 1.09 |
| java | 50 | 18,508 | 0.57 | 2.08 | 114.4 | 1.17 |
| node | 50 | 14,881 | 3.15 | 8.80 | 178.4 | 1.74 |
| bun | 200 | 19,962 | 2.21 | 8.16 | 184.3 | 0.92 |
| rust | 200 | 19,418 | 1.97 | 7.15 | 4.0 | 1.15 |
| slang | 200 | 19,132 | 1.85 | 6.92 | 4.6 | 1.50 |
| go | 200 | 18,553 | 2.10 | 7.78 | 9.8 | 1.09 |
| java | 200 | 17,911 | 2.17 | 7.71 | 116.8 | 1.12 |
| node | 200 | 15,062 | 13.03 | 17.28 | 187.2 | 1.73 |

## Changes made to run on this host

- `setup_host.sh` installs the OS's Postgres where 16 is not packaged
  (18 on Ubuntu 26.04), and builds wrk2 with its Lua bytecode emitted as
  C: the bundled LuaJIT's ELF object is read as corrupt by 26.04's
  binutils, which left every fixed-rate run panicking on start.
- `bench/compute/cs/Compute.csproj` targets `net10.0`, like the suite's
  other C# projects (the build failed with NETSDK1005). C# still failed
  conformance and was left out.
- The slang programs read their settings with `to_int` instead of an
  `extern fn atoi`, and the API scans an id with `for c in s` instead of
  copying it to bytes. No implementation's logic, libraries or flags
  changed; slang's gains since the last run come from the compiler and
  runtime it was built with.

# Earlier run 2026-09-17: light tier only (interim)

**This is a partial run, published early.** It covers only the **light
tier** (`http-static`, `compute`) of the suite defined in
[`bench/SPEC.md`](https://github.com/dolphlabs/slang/blob/dev/bench/SPEC.md):
raw connection handling and CPU + allocation throughput, with no
database and no JSON in the loop. The **heavy tier** (a Postgres-backed
JSON API and a big-data batch job — the workloads that exercise a
driver, a connection pool, and a JSON codec under load) was aborted
partway through a `ROUNDS=3` run to stop runaway compute spend, and is
not included here. The 2026-11-23 run above is the first full run, heavy
tier included.

**The host was undersized for a publish-grade run.** 4 vCPUs / 15 GiB
RAM on Docker overlay storage, run via a Cursor background agent —
well below the 16+ cores / 64 GiB+ / local NVMe, dedicated-host bar
[`bench/CURSOR.md`](https://github.com/dolphlabs/slang/blob/dev/bench/CURSOR.md)
sets for a result meant to be trusted. Absolute numbers here (a 4-core
box serving both the app *and* the load generator *and* Postgres on
the same four cores) are lower and noisier than a dedicated box would
give; treat rankings as a rough first read, not a final word.

**Shown here: C#, Java, Go, Rust, Bun, Node.js, and slang.** The suite
also measures C and Python on every run (see the run's own
`results.json` for those), but this page's comparison set is
restricted to the seven above.

The suite gates every language behind a conformance check before
measuring it (`bench/suite/lib/conformance.py`) — a language that
fails to build or fails conformance is reported as failed, not
measured, so a number here means the implementation actually did the
work, not just that it ran. All nine languages passed the light-tier
gate on this run.

## Machine

| field | value |
|---|---|
| date (UTC) | 2026-09-17 20:34 |
| OS / kernel | Ubuntu 24.04.4 LTS, `6.12.94+` |
| CPU | Intel Xeon (cloud vCPU), 4 cores, 1 thread/core, 1 socket |
| RAM | 15 GiB, no swap |
| virtualization | Docker (overlay storage) |
| CPU split | server `0-1` (2 cores), load generator `2`, db `3` (unused by the light tier) |
| rounds | 3 |
| go | go1.24.1 linux/amd64 |
| rustc | 1.95.0 |
| dotnet | 10.0.401 |
| java / javac | OpenJDK 21.0.12 |
| bun | 1.2.5 |
| node | v22.14.0 |
| wrk | debian/4.1.0-4build2 \[epoll\] |
| commit measured | `0fad8dcc9bf191519fe3a15b1eb6e56ef8715aab` |

Run id `20260917T203432Z-cursor-scaled20`. Full `env.json` /
`results.json` / raw logs are in the PR this run shipped in.

## `compute`

CPU-bound: prime counting plus small allocations across many
concurrent tasks (`bench/suite/light/compute/*`, `CC_TASKS=1000
CC_WORK=20000 CC_ALLOC=200`), every language checked against Go's
`total_primes`/`total_alloc_sum` for correctness before timing counts.
Median of 3 rounds, sorted fastest first.

| lang | wall ms | tasks/s | peak RSS MB | CPU s |
|---|---:|---:|---:|---:|
| rust | 1,498 | 667 | 10.1 | 2.73 |
| slang | 1,757 | 569 | 13.3 | 3.21 |
| bun | 1,785 | 560 | 88.4 | 3.21 |
| node | 1,801 | 555 | 81.1 | 3.58 |
| java | 1,990 | 502 | 72.5 | 3.69 |
| csharp | 2,072 | 482 | 41.7 | 3.60 |
| go | 2,637 | 379 | 8.3 | 5.22 |

## `http-static`

`GET /`, a fixed 200-byte body, `wrk -c{50,200} -d30s --latency`.
Median of 3 rounds, sorted by req/s (fastest first).

None of these implementations parse an HTTP request -- every language's
`http-static` entry is a raw-socket responder (slang's is
`bench/http/main.sl`/`go_raw`'s shape; see
[`bench/http/README.md`](https://github.com/dolphlabs/slang/blob/dev/bench/http/README.md)'s
axis table). This tier answers "how fast is the socket layer," not
"what does a real HTTP server cost" -- `bench/run_http_realserver.sh`
is the harness for that question, and it is not this one.

### 50 connections

| lang | req/s | p50 ms | p99 ms | peak RSS MB | CPU cores |
|---|---:|---:|---:|---:|---:|
| slang | 39,857 | 0.33 | 1.01 | 2.9 | 1.03 |
| java | 38,942 | 0.36 | 1.14 | 125.6 | 1.30 |
| go | 38,439 | 0.30 | 1.06 | 9.6 | 1.12 |
| bun | 38,043 | 0.27 | 1.19 | 146.0 | 0.73 |
| rust | 38,021 | 0.26 | 0.97 | 3.2 | 1.22 |
| csharp | 33,030 | 0.31 | 1.16 | 40.0 | 1.86 |
| node | 29,190 | 1.60 | 4.26 | 184.6 | 1.64 |

### 200 connections

| lang | req/s | p50 ms | p99 ms | peak RSS MB | CPU cores |
|---|---:|---:|---:|---:|---:|
| bun | 38,117 | 1.30 | 4.65 | 238.3 | 0.88 |
| rust | 37,595 | 1.00 | 3.68 | 3.6 | 1.16 |
| java | 37,017 | 1.16 | 4.13 | 124.3 | 1.29 |
| go | 36,492 | 1.13 | 4.13 | 9.8 | 1.09 |
| slang | 35,553 | 1.31 | 4.44 | 4.2 | 1.04 |
| csharp | 35,305 | 1.20 | 4.35 | 40.8 | 1.78 |
| node | 29,541 | 6.66 | 9.28 | 205.5 | 1.60 |

## Reading these numbers

All seven are within a fairly narrow band on raw throughput at this
scale — a few thousand req/s apart on a 4-core box is not a strong
signal either way, and Node's lower numbers here are a known shape for
its single-process baseline HTTP server under this harness, not a
general Node.js finding. **Memory is the more legible gap**: slang,
Rust, Go and C sit in single-digit-to-low-double-digit MB; Bun, Node,
and Java's JIT-warmed footprint run into the hundreds. None of this
substitutes for the heavy tier, which is where a driver, a connection
pool, and JSON encode/decode under sustained load will separate these
runtimes more than an empty HTTP response does.

## Known gaps in this run

- **Heavy tier not run.** No `api` (Postgres-backed JSON service) or
  `batch` (big-data CSV aggregate) numbers exist yet for any language.
- **Java's `api` implementation failed conformance** on this host (no
  `bench.Main` sources were present for the Maven build to compile) —
  irrelevant to the light-tier numbers above, which don't touch it,
  but it means Java's heavy-tier numbers aren't just missing, they're
  currently broken and need a fix before the next run.
- Host is a 4-core cloud VM sharing its cores between the server under
  test, the load generator, and Postgres — see `bench/CURSOR.md` for
  why that matters and what a publish-grade host looks like.

---

slang is built and maintained by **Dolphlabs** (Dolph Tech Limited) — https://dolphlabs.com
