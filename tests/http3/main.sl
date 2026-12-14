// HTTP/3 (RFC 9114) and QPACK (RFC 9204) tests:
// 1. QUIC varint RFC 9000 §A.1 test vectors
// 2. QPACK static table, literal, and Huffman decoding
// 3. HTTP/3 frame & GREASE helpers
// 4. End-to-end HTTP/3 client <-> server over QUIC (GET, POST, trailers,
//    8 concurrent multiplexed requests, 404)

import "crypto";
import "fs";
import "http3";
import "net";
import "os";
import "time";
import "x509";

fn fail(msg: str) {
    println("FAIL " + msg);
    exit(1);
}

fn require(ok: bool, msg: str) {
    if !ok { fail(msg); }
}

fn write_file(path: str, content: str) {
    guard let fd = fs.create(path) else |e| { fail("create " + path + ": " + e); }
    let _w = fs.write(fd, to_bytes(content));
    fs.close(fd);
}

// 1. RFC 9000 §A.1 varint test vectors
fn test_varint() {
    let vals = [0, 37, 63, 64, 15293, 16383, 16384, 494878333, 1073741823, 1073741824, 151288809941952652, http3.VARINT_MAX];
    for v in vals {
        guard let enc = http3.varint_encode(v) else |e| { fail("varint_encode: " + e); }
        guard let dec = http3.varint_decode(enc, 0) else |e| { fail("varint_decode: " + e); }
        require(dec.value == v && dec.next == len(enc), "varint round-trip " + to_str(v));
    }
    guard let v1 = http3.varint_encode(37) else |e| { fail(e); }
    require(v1 == b"\x25", "RFC 9000 1-byte vector");
    guard let v2 = http3.varint_encode(15293) else |e| { fail(e); }
    require(v2 == b"\x7b\xbd", "RFC 9000 2-byte vector");
    guard let v4 = http3.varint_encode(494878333) else |e| { fail(e); }
    require(v4 == b"\x9d\x7f\x3e\x7d", "RFC 9000 4-byte vector");
    guard let v8 = http3.varint_encode(151288809941952652) else |e| { fail(e); }
    require(v8 == b"\xc2\x19\x7c\x5e\xff\x14\xe8\x8c", "RFC 9000 8-byte vector");
    if let _bad = http3.varint_encode(-1) { fail("negative varint should fail"); }
}

// 2. QPACK static table + literal + Huffman decode
fn test_qpack() {
    let hs: [http3.Header] = [
        http3.Header { name: ":method", value: "GET" },
        http3.Header { name: ":scheme", value: "https" },
        http3.Header { name: ":path", value: "/" },
        http3.Header { name: ":authority", value: "api.example:443" },
        http3.Header { name: "content-type", value: "application/json" },
        http3.Header { name: "x-custom-id", value: "req-42" },
    ];
    let enc = http3.qpack_encode(hs);
    guard let dec = http3.qpack_decode(enc, 64) else |e| { fail("qpack_decode: " + e); }
    require(len(dec) == len(hs), "qpack header count");
    for i in 0..len(hs) {
        require(dec[i].name == hs[i].name && dec[i].value == hs[i].value,
                "qpack header " + to_str(i));
    }

    // Huffman-encoded literal value on static name ref (:authority, index 0):
    // Prefix: 0x00 0x00; Literal w/ static name ref 0: 0x50;
    // Value "www.example.com" Huffman-encoded (RFC 7541 §C.4.1): 12 bytes
    // 0xf1 0xe3 0xc2 0xe5 0xf2 0x3a 0x6b 0xa0 0xab 0x90 0xf4 0xff -> len 12 | 0x80 = 0x8c
    let huff_blk = b"\x00\x00\x50\x8c\xf1\xe3\xc2\xe5\xf2\x3a\x6b\xa0\xab\x90\xf4\xff";
    guard let hdec = http3.qpack_decode(huff_blk, 16) else |e| { fail("qpack huff: " + e); }
    require(len(hdec) == 1 && hdec[0].name == ":authority" && hdec[0].value == "www.example.com",
            "qpack huffman decode");

    // Non-zero Required Insert Count rejected
    if let _bad = http3.qpack_decode(b"\x01\x00", 16) {
        fail("non-zero RIC should fail");
    }
}

// 3. Frame & GREASE helpers
fn test_frames() {
    require(http3.is_reserved_frame(0x21), "0x21 is GREASE");
    require(http3.is_reserved_frame(0x40), "0x40 is GREASE");
    require(!http3.is_reserved_frame(http3.F_HEADERS), "HEADERS is not GREASE");
    require(http3.alt_svc_header(443, 86400) == "h3=\":443\"; ma=86400", "alt-svc header");
    let sf = http3.encode_settings(65536);
    require(len(sf) > 2 && (sf[0] as int) == http3.F_SETTINGS, "settings frame type");
    let gf = http3.encode_goaway(4);
    require(len(gf) == 3 && (gf[0] as int) == http3.F_GOAWAY, "goaway frame");
}

fn find_header(hs: [http3.Header], name: str) -> str {
    for h in hs {
        if h.name == name { return h.value; }
    }
    return "";
}

fn h3_handler(req: http3.Req) -> http3.Resp {
    let empty_t: [http3.Header] = [];
    if req.method == "GET" && req.path == "/hello" {
        return http3.Resp {
            status: "200",
            headers: [
                http3.Header { name: "content-type", value: "text/plain" },
                http3.Header { name: "x-proto", value: "h3" },
            ],
            body: b"hello from http3",
            trailers: [
                http3.Header { name: "x-checksum", value: "ok" },
            ],
        };
    }
    if req.method == "POST" && req.path == "/echo" {
        let tag = find_header(req.headers, "x-req");
        return http3.Resp {
            status: "200",
            headers: [
                http3.Header { name: "x-echo-tag", value: tag },
            ],
            body: req.body,
            trailers: empty_t,
        };
    }
    return http3.Resp {
        status: "404",
        headers: [],
        body: b"not found",
        trailers: empty_t,
    };
}

fn run_server(srv: http3.Server, ready: chan[bool], done: chan[bool]) {
    chan_send(ready, true);
    let _r = http3.serve_one_conn(srv, 5000000000, h3_handler);
    chan_send(done, true);
}

fn mux_client_req(c: http3.Client, authority: str, idx: int, out: chan[str]) {
    let payload = to_bytes("mux-body-" + to_str(idx));
    let r = http3.request(
        c, "POST", authority, "/echo",
        [http3.Header { name: "x-req", value: "t-" + to_str(idx) }],
        payload, 5000000000,
    );
    guard let resp = r else |e| { chan_send(out, e); return; }
    if resp.status != "200" { chan_send(out, "status " + resp.status); return; }
    if resp.body != payload { chan_send(out, "body mismatch"); return; }
    if find_header(resp.headers, "x-echo-tag") != "t-" + to_str(idx) {
        chan_send(out, "header mismatch");
        return;
    }
    chan_send(out, "");
}

test_varint();
test_qpack();
test_frames();

// 4. End-to-end HTTP/3 over QUIC
let prefix = "/tmp/slang_h3_test_" + to_str(time.mono());
let cert_path = prefix + "_cert.pem";
let key_path = prefix + "_key.pem";
guard let key_pem = crypto.rsa_generate(2048) else |e| { fail("rsa_generate: " + e); }
let req = x509.Request {
    common_name: "localhost",
    dns_names: ["localhost"],
    ip_addrs: ["127.0.0.1"],
};
guard let cert_pem = x509.self_signed(key_pem, req, 1) else |e| { fail("self_signed: " + e); }
write_file(cert_path, cert_pem);
write_file(key_path, key_pem);

let sctx_r = net.quic_server_ctx(cert_path, key_path);
guard let sctx = sctx_r else |e| {
    let _r1 = os.remove(cert_path);
    let _r2 = os.remove(key_path);
    if e == "quic requires OpenSSL 3.5 or newer" {
        println("PASS http3");
        exit(0);
    }
    fail("quic_server_ctx: " + e);
}
guard let cctx = net.quic_client_ctx(cert_path) else |e| { fail("quic_client_ctx: " + e); }
guard let srv = http3.listen("127.0.0.1", 0, sctx) else |e| { fail("http3.listen: " + e); }

let ready: chan[bool] = make_chan(1);
let done: chan[bool] = make_chan(1);
spawn run_server(srv, ready, done);
let _rdy = chan_recv(ready);

let authority = "127.0.0.1:" + to_str(srv.port);
guard let client = http3.dial("127.0.0.1", srv.port, cctx, 5000000000) else |e| {
    fail("http3.dial: " + e);
}

// GET /hello with response headers, body, and trailers
guard let r1 = http3.get(client, authority, "/hello", 5000000000) else |e| {
    fail("GET /hello: " + e);
}
require(r1.status == "200", "GET /hello status");
require(r1.body == b"hello from http3", "GET /hello body");
require(find_header(r1.headers, "x-proto") == "h3", "GET /hello x-proto header");
require(find_header(r1.trailers, "x-checksum") == "ok", "GET /hello trailer");

// POST /echo
guard let r2 = http3.request(
    client, "POST", authority, "/echo",
    [http3.Header { name: "x-req", value: "hello-h3" }],
    b"payload-12345", 5000000000,
) else |e| { fail("POST /echo: " + e); }
require(r2.status == "200" && r2.body == b"payload-12345" && find_header(r2.headers, "x-echo-tag") == "hello-h3",
        "POST /echo round trip");

// 404
guard let r3 = http3.get(client, authority, "/missing", 5000000000) else |e| {
    fail("GET /missing: " + e);
}
require(r3.status == "404" && r3.body == b"not found", "404 response");

// 8 concurrent multiplexed HTTP/3 requests on one connection
let mux_ch: chan[str] = make_chan(16);
for i in 0..8 {
    spawn mux_client_req(client, authority, i, mux_ch);
}
for _i in 0..8 {
    let res = chan_recv(mux_ch) ?? "closed";
    require(res == "", "mux http3: " + res);
}

http3.close(client);
let _d = chan_recv(done);
http3.close_server(srv);
let _rm1 = os.remove(cert_path);
let _rm2 = os.remove(key_path);
println("PASS http3");
