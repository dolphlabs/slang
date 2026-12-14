# http3

> Package http3.

HTTP/3 (RFC 9114) and QPACK (RFC 9204) client and server over QUIC
(`net.quic_*`, OpenSSL 3.5+), written in slang.

```slang
import "http3";
import "net";

guard let ctx = net.quic_client_ctx("") else |e| { return; }
guard let client = http3.dial("example.com", 443, ctx, 5000000000) else |e| { return; }
guard let resp = http3.get(client, "example.com", "/", 5000000000) else |e| { return; }
println(resp.status);
http3.close(client);
```

- **QUIC varints & framing** (`varint_encode`, `varint_decode`, `encode_frame`,
  `read_frame`, `encode_settings`, `encode_goaway`, `is_reserved_frame`,
  `alt_svc_header`): RFC 9000 §16 62-bit variable-length integers and RFC 9114
  frames with GREASE/unknown-frame skipping.
- **QPACK** (`qpack_encode`, `qpack_decode`): all 99 RFC 9204 static table
  entries, literal field lines, and canonical Huffman decoding (reusing
  `http2.huff_decode`), advertising `SETTINGS_QPACK_MAX_TABLE_CAPACITY = 0` so
  header blocks never block on encoder/decoder streams.
- **Client & Server** (`dial`, `request`, `get`, `close`; `listen`, `serve_fn`,
  `serve_one_conn`, `close_server`): concurrent multiplexed bidirectional QUIC
  streams per connection, response trailers, and `H3_REQUEST_CANCELLED` stream
  resets on deadline expiry. On OpenSSL < 3.5, `net.quic_*` returns a clear
  runtime error while varint/QPACK/frame helpers remain usable everywhere.

## API

### `gc struct Response`

### `gc struct Client`

### `fn dial(host: str, port: int, ctx: rawptr, timeout_ns: int) -> result[Client, str]`

Connect to an HTTP/3 server over QUIC, negotiate ALPN "h3", and send the client control stream SETTINGS frame.

### `fn request(c: Client, method: str, authority: str, path: str, headers: [Header], body: bytes, timeout_ns: int) -> result[Response, str]`

Send one HTTP/3 request on a fresh bidirectional QUIC stream and read the complete response (status, headers, body, and optional trailers).

### `fn get(c: Client, authority: str, path: str, timeout_ns: int) -> result[Response, str]`

### `fn close(c: Client)`

### `let F_DATA = 0x00;`

Frame types (RFC 9114 §7.2)

### `let F_HEADERS = 0x01;`

### `let F_CANCEL_PUSH = 0x03;`

### `let F_SETTINGS = 0x04;`

### `let F_PUSH_PROMISE = 0x05;`

### `let F_GOAWAY = 0x07;`

### `let F_MAX_PUSH_ID = 0x0d;`

### `let STREAM_CONTROL = 0x00;`

Unidirectional stream types (RFC 9114 §6.2 & RFC 9204 §4.2)

### `let STREAM_PUSH = 0x01;`

### `let STREAM_QPACK_ENCODER = 0x02;`

### `let STREAM_QPACK_DECODER = 0x03;`

### `let SETTINGS_QPACK_MAX_TABLE_CAPACITY = 0x01;`

Settings identifiers (RFC 9114 §7.2.4.1 & RFC 9204 §5)

### `let SETTINGS_MAX_FIELD_SECTION_SIZE = 0x06;`

### `let SETTINGS_QPACK_BLOCKED_STREAMS = 0x07;`

### `let H3_NO_ERROR = 0x100;`

HTTP/3 error codes (RFC 9114 §8.1)

### `let H3_GENERAL_PROTOCOL_ERROR = 0x101;`

### `let H3_INTERNAL_ERROR = 0x102;`

### `let H3_STREAM_CREATION_ERROR = 0x103;`

### `let H3_CLOSED_CRITICAL_STREAM = 0x104;`

### `let H3_FRAME_UNEXPECTED = 0x105;`

### `let H3_FRAME_ERROR = 0x106;`

### `let H3_EXCESSIVE_LOAD = 0x107;`

### `let H3_ID_ERROR = 0x108;`

### `let H3_SETTINGS_ERROR = 0x109;`

### `let H3_MISSING_SETTINGS = 0x10a;`

### `let H3_REQUEST_REJECTED = 0x10b;`

### `let H3_REQUEST_CANCELLED = 0x10c;`

### `let H3_REQUEST_INCOMPLETE = 0x10d;`

### `let H3_MESSAGE_ERROR = 0x10e;`

### `let H3_CONNECT_ERROR = 0x10f;`

### `let H3_VERSION_FALLBACK = 0x110;`

### `let DEFAULT_MAX_HEADER_BYTES = 65536;`

### `let DEFAULT_MAX_BODY_BYTES = 16777216;`

### `let DEFAULT_MAX_HEADERS = 128;`

### `gc struct Frame`

### `fn is_reserved_frame(ftype: int) -> bool`

RFC 9114 §9: reserved GREASE frame types (0x1f * N + 0x21) must be ignored.

### `fn encode_frame(ftype: int, payload: bytes) -> result[bytes, str]`

### `fn encode_settings(max_field_section_size: int) -> bytes`

### `fn encode_goaway(stream_id: int) -> bytes`

### `fn read_frame(stream: rawptr, max_payload: int, dl: until) -> result[opt[Frame], str]`

Read one HTTP/3 frame from a QUIC stream. Returns ok(none) on clean FIN.

### `fn alt_svc_header(port: int, max_age_sec: int) -> str`

Format an Alt-Svc response header value advertising HTTP/3 on the given UDP port.

### `gc struct Header`

### `fn qpack_encode(headers: [Header]) -> bytes`

### `fn qpack_decode(block: bytes, max_headers: int) -> result[[Header], str]`

### `gc struct Req`

### `gc struct Resp`

### `gc struct Server`

### `fn listen(host: str, port: int, ctx: rawptr) -> result[Server, str]`

### `fn close_server(srv: Server)`

### `fn serve_fn(srv: Server, handler: fn(Req) -> Resp)`

Accept and serve HTTP/3 connections until close_server(srv) is called.

### `fn serve_one_conn(srv: Server, timeout_ns: int, handler: fn(Req) -> Resp) -> result[bool, str]`

Accept and serve a single HTTP/3 connection until it closes (useful in tests).

### `let VARINT_MAX = 4611686018427387903; // (1 << 62) - 1`

### `gc struct VarintRes`

### `fn varint_encode(v: int) -> result[bytes, str]`

### `fn varint_decode(b: bytes, off: int) -> result[VarintRes, str]`

### `fn stream_read_exact(stream: rawptr, n: int, dl: until) -> result[bytes, str]`

### `fn stream_write_all(stream: rawptr, data: bytes, dl: until) -> result[bool, str]`

### `fn varint_read_stream(stream: rawptr, dl: until) -> result[opt[int], str]`

Read one QUIC varint from a QUIC stream. Returns ok(none) on clean EOF before the first byte; returns err on a truncated varint or transport error.

---

slang is built and maintained by **Dolphlabs** (Dolph Tech Limited) — https://dolphlabs.com
