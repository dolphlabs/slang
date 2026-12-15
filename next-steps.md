# next steps

Active ecosystem roadmap for `slang` and `zokor`, updated `2026-12-15`.
Every package is built for **efficiency** (low latency, high throughput, pooled HTTP/2+TLS via `httpc`), **low memory** (less memory than Go, minimal allocations per request), **AI-friendliness** (small, uniform, predictable APIs requiring fewer tokens to call), and **full `zokor` compatibility** (drop-in request/webhook helpers, typed responses, zero global mutable state).

Work top to bottom and tick items off as each package ships:

## 1. Payments & SaaS Primitives

- [x] **1. `dolphlabs/stripe`** (`v0.1.0`):
  Typed Stripe API client (Checkout Sessions, PaymentIntents, Customers, Subscriptions, Refunds) with pooled `httpc.Client`, automatic `Idempotency-Key` support, form-encoded POST requests, and constant-time `Stripe-Signature` (`t=...,v1=...` HMAC-SHA256) webhook verification with replay-window protection (`zokor` compatible).
- [x] **2. `dolphlabs/paystack`** (`v0.1.0`):
  Typed Paystack API client (Initialize/Verify Transaction, Charge Authorization, Customers, Plans, Subscriptions, Transfers, Refunds) with pooled `httpc.Client` and constant-time `X-Paystack-Signature` (HMAC-SHA512) webhook verification (`zokor` compatible).
- [x] **3. `dolphlabs/flutterwave`** (`v0.1.0`):
  Typed Flutterwave v3 API client (Standard Payments, Verify Transaction, Subscriptions, Transfers, Refunds, Virtual Accounts) with pooled `httpc.Client` and constant-time `verif-hash` / HMAC webhook verification (`zokor` compatible).
- [x] **4. `dolphlabs/bachs`** (`v0.1.0`):
  Typed Bachs (`bachs.io`) API client with automatic `sk_live_` / `sk_sandbox_` environment routing (`api.bachs.io` / `sandbox-api.bachs.io`), Checkout Sessions (`/v1/checkout-sessions`), Customers, Subscriptions, Collections, Payouts, Idempotency keys, and constant-time `X-Bachs-Signature` / `X-Bachs-Signature-V2` (`t=...,v1=...`) webhook verification with replay-window protection (`zokor` compatible).
- [x] **5. `dolphlabs/push`** (`v0.1.0`):
  Mobile & web push notifications: APNs (over pooled HTTP/2 + cached ES256 JWT), FCM HTTP v1 (RS256 OAuth2 service account + token cache), and Web Push (RFC 8292 VAPID ES256).

## 2. AI / LLM & Agent Ecosystem

- [ ] **6. `dolphlabs/ai`**:
  Unified typed client for OpenAI, Anthropic, and Gemini APIs — chat completions, streaming SSE (`stdlib/httpc` + `stdlib/sse`), tool/function calling, structured JSON outputs, and embeddings.
- [ ] **7. `dolphlabs/mcp`**:
  Model Context Protocol (MCP) server & client SDK (JSON-RPC 2.0 over stdio and Streamable HTTP/SSE) so `slang` and `zokor` services expose tools/resources directly to AI agents.
- [ ] **8. `dolphlabs/qdrant`**:
  Typed Qdrant HTTP/gRPC vector-database client for semantic search & RAG, pairing with `stdlib/math/vec`.

## 3. Production Observability & Secrets

- [x] **9. `dolphlabs/otlp`** (`v0.1.0`):
  Standalone OpenTelemetry OTLP/HTTP JSON exporter for traces, metrics, and logs to Grafana Tempo/Loki/Mimir, Datadog, or Honeycomb.
- [x] **10. `dolphlabs/sentry`** (`v0.1.0`):
  Error & panic reporting SDK (Sentry Envelope API, tags, breadcrumbs, `zokor` HTTP error capture helper).
- [x] **11. `dolphlabs/secrets`** (`v0.1.0`):
  Unified secret-manager client for HashiCorp Vault (KV v2/v1 + Enterprise namespaces), AWS Secrets Manager (`stdlib/sigv4`), GCP Secret Manager (RS256 OAuth2), and Memory with mutex-guarded TTL caching and rotation.

## 4. Cloud & Background Jobs

- [x] **12. `dolphlabs/dynamodb`** (`v0.1.0`):
  AWS DynamoDB client over `stdlib/sigv4` (GetItem, PutItem, UpdateItem, DeleteItem, Query, Scan, conditional writes, batch, transactions).
- [x] **13. `dolphlabs/queue`** (`v0.1.1`):
  Standalone Memory-, Redis-, Postgres-, or custom `Store[C]`-backed background job queue with retries, exponential backoff, 5-field cron schedules, dead-letter queues, and concurrent worker pools.

## 5. Media & Documents

- [x] **14. `dolphlabs/image`** (`v0.1.0`):
  Pure-Slang image resize, crop, thumbnail, PNG/BMP codecs, header-only format/dimension probe (PNG/JPEG/WebP/GIF/BMP), and lossless EXIF/metadata stripping for user uploads.
- [x] **15. `dolphlabs/pdf`** (`v0.1.0`):
  Pure-Slang programmatic PDF 1.4 generation with Standard 14 fonts, styled tables, FlateDecode compression, and RGB image embedding for invoices, receipts, and reports.
