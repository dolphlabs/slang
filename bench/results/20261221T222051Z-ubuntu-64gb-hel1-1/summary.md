# Benchmark run 20261221T222051Z-ubuntu-64gb-hel1-1

- commit `be8f2341ac84cff58b3aa7dd11be637cf4b16383`
- Ubuntu 26.04.1 LTS, kernel 7.0.0-48-generic, 16 cpus, 61Gi RAM
- cpu split: server `0-7` (8 workers), load generator `8-11`, database `12-15`
- rounds: 3; medians shown
- host check: **FAILED, numbers not comparable with other hosts** (rust compute 800 ms, baseline 1577 ±20%); steal 0.0% of CPU time over the run

**Failed and not measured:** none

## api / mix — 512 connections

| lang | req/s | p50 ms | p99 ms | p99.9 ms | errors | peak RSS MB | CPU cores | DB CPU |
|---|---|---|---|---|---|---|---|---|
| rust | 85,278 | 6.71 | 9.00 | — | 0.00% | 139.1 | 7.51 | 3.88 |
| slang | 80,660 | 7.00 | 9.78 | — | 0.00% | 90.4 | 7.84 | 3.70 |
| go | 68,396 | 8.04 | 12.76 | — | 0.00% | 197.9 | 7.28 | 3.61 |

## api / mix — 64 connections

| lang | req/s | p50 ms | p99 ms | p99.9 ms | errors | peak RSS MB | CPU cores | DB CPU |
|---|---|---|---|---|---|---|---|---|
| rust | 79,844 | 0.69 | 2.36 | — | 0.00% | 105.9 | 6.97 | 3.88 |
| slang | 77,539 | 0.73 | 2.45 | — | 0.00% | 34.0 | 7.63 | 3.77 |
| go | 61,828 | 0.92 | 3.31 | — | 0.00% | 74.4 | 7.08 | 3.54 |

## api / mix — fixed 10000/s (wrk2)

| lang | req/s | p50 ms | p99 ms | p99.9 ms | errors | peak RSS MB | CPU cores | DB CPU |
|---|---|---|---|---|---|---|---|---|
| go | 9,927 | 0.98 | 2.04 | 2.60 | 0.00% | 129.8 | 1.08 | — |
| rust | 9,927 | 0.95 | 1.98 | 3.10 | 0.00% | 115.3 | 0.77 | — |
| slang | 9,927 | 0.99 | 2.11 | 2.70 | 0.00% | 100.0 | 1.14 | — |

## api / mix — fixed 2000/s (wrk2)

| lang | req/s | p50 ms | p99 ms | p99.9 ms | errors | peak RSS MB | CPU cores | DB CPU |
|---|---|---|---|---|---|---|---|---|
| go | 1,991 | 0.87 | 1.96 | 3.38 | 0.00% | 244.9 | 0.23 | — |
| slang | 1,991 | 0.88 | 1.94 | 2.95 | 0.00% | 102.8 | 0.25 | — |
| rust | 1,991 | 0.90 | 1.96 | 3.19 | 0.00% | 125.9 | 0.16 | — |

## api / point — 512 connections

| lang | req/s | p50 ms | p99 ms | p99.9 ms | errors | peak RSS MB | CPU cores | DB CPU |
|---|---|---|---|---|---|---|---|---|
| slang | 122,166 | 4.14 | 4.97 | — | 0.00% | 64.0 | 6.79 | 3.90 |
| rust | 120,271 | 4.21 | 5.70 | — | 0.00% | 49.7 | 4.33 | 3.87 |
| go | 101,923 | 4.95 | 6.54 | — | 0.00% | 88.8 | 5.20 | 3.87 |

## api / point — 64 connections

| lang | req/s | p50 ms | p99 ms | p99.9 ms | errors | peak RSS MB | CPU cores | DB CPU |
|---|---|---|---|---|---|---|---|---|
| slang | 120,777 | 0.52 | 0.97 | — | 0.00% | 72.5 | 6.18 | 3.90 |
| rust | 119,901 | 0.51 | 1.10 | — | 0.00% | 118.9 | 4.29 | 3.85 |
| go | 103,073 | 0.60 | 1.16 | — | 0.00% | 197.1 | 5.15 | 3.90 |

## api / quote — 512 connections

| lang | req/s | p50 ms | p99 ms | p99.9 ms | errors | peak RSS MB | CPU cores | DB CPU |
|---|---|---|---|---|---|---|---|---|
| rust | 20,681 | 25.21 | 50.28 | — | 0.00% | 154.0 | 7.92 | 0.00 |
| slang | 18,165 | 27.63 | 38.96 | — | 0.00% | 102.2 | 7.92 | 0.00 |
| go | 17,132 | 25.97 | 186.01 | — | 0.00% | 293.9 | 7.80 | 0.00 |

## api / quote — 64 connections

| lang | req/s | p50 ms | p99 ms | p99.9 ms | errors | peak RSS MB | CPU cores | DB CPU |
|---|---|---|---|---|---|---|---|---|
| rust | 21,062 | 2.95 | 6.39 | — | 0.00% | 79.5 | 7.92 | 0.00 |
| slang | 18,509 | 3.38 | 7.04 | — | 0.00% | 66.6 | 7.92 | 0.00 |
| go | 15,386 | 3.63 | 25.42 | — | 0.00% | 105.9 | 7.77 | 0.00 |

## batch

| lang | wall s | peak RSS MB | CPU s | output agrees |
|---|---|---|---|---|
| rust | 4.35 | 5,404.0 | 29.0 | yes |
| slang | 4.86 | 1,665.2 | 35.3 | yes |
| go | 9.62 | 5,439.6 | 47.4 | yes |

## compute

| lang | wall ms | tasks/s | peak RSS MB | CPU s |
|---|---|---|---|---|
| rust | 803 | 1,245 | 12.9 | 4.8 |
| slang | 902 | 1,108 | 7.8 | 6.5 |
| go | 957 | 1,044 | 8.7 | 6.5 |

## http / static — 200 connections

| lang | req/s | p50 ms | p99 ms | p99.9 ms | errors | peak RSS MB | CPU cores |
|---|---|---|---|---|---|---|---|
| slang | 59,972 | 0.61 | 2.04 | — | 0.00% | 5.1 | 5.09 |
| rust | 59,845 | 0.57 | 1.97 | — | 0.00% | 4.2 | 2.60 |
| go | 59,446 | 0.67 | 2.29 | — | 0.00% | 11.3 | 2.95 |

## http / static — 50 connections

| lang | req/s | p50 ms | p99 ms | p99.9 ms | errors | peak RSS MB | CPU cores |
|---|---|---|---|---|---|---|---|
| slang | 60,220 | 0.22 | 0.68 | — | 0.00% | 3.5 | 5.05 |
| rust | 59,867 | 0.19 | 0.66 | — | 0.00% | 3.8 | 2.59 |
| go | 59,731 | 0.25 | 0.71 | — | 0.00% | 11.1 | 2.98 |

