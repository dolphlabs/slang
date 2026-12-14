// QUIC transport tests (RFC 9000/9001/9002 over OpenSSL 3.5+):
// handshake + ALPN "h3", bidirectional stream echo + conclude/FIN,
// unidirectional stream, concurrent multiplexed streams, stream reset,
// and deadline timeout. On OpenSSL < 3.5, verifies clean fallback error.

import "crypto";
import "fs";
import "net";
import "os";
import "strings";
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

fn read_all(stream: rawptr, dl: until) -> result[bytes, str] {
    let out = b"";
    while true {
        let r = net.quic_stream_read(stream, 4096, dl);
        guard let chunk = r else |e| { return err(e); }
        if len(chunk) == 0 {
            break;
        }
        out = out + chunk;
    }
    return ok(out);
}

fn write_all(stream: rawptr, data: bytes, dl: until) -> result[bool, str] {
    let off = 0;
    while off < len(data) {
        let r = net.quic_stream_write(stream, data[off..len(data)], dl);
        guard let n = r else |e| { return err(e); }
        if n <= 0 { return err("short write"); }
        off = off + n;
    }
    return ok(true);
}

fn handle_server_stream(s: rawptr, uni_got: chan[bytes], reset_got: chan[str]) {
    let dl = until_of(time.mono() + 5000000000);
    if net.quic_stream_is_uni(s) {
        let rr = read_all(s, dl);
        guard let body = rr else |e| {
            net.quic_stream_close(s);
            chan_send(uni_got, to_bytes("ERR:" + e));
            return;
        }
        net.quic_stream_close(s);
        chan_send(uni_got, body);
        return;
    }
    // Bidirectional stream: read request until FIN.
    let rr = read_all(s, dl);
    guard let req = rr else |e| {
        net.quic_stream_close(s);
        chan_send(reset_got, e);
        return;
    }
    if req == b"reset-me" {
        net.quic_stream_reset(s, 268);
        net.quic_stream_close(s);
        return;
    }
    let _w = write_all(s, b"echo:" + req, dl);
    let _c = net.quic_stream_conclude(s);
    net.quic_stream_close(s);
}

fn server_task(listener: rawptr, ready: chan[bool], uni_got: chan[bytes], reset_got: chan[str], done: chan[bool]) {
    chan_send(ready, true);
    let dl = until_of(time.mono() + 5000000000);
    let ar = net.quic_accept(listener, dl);
    guard let conn = ar else |e| {
        fail("quic_accept: " + e);
    }
    require(net.quic_alpn(conn) == "h3", "server ALPN should be h3, got: " + net.quic_alpn(conn));

    // Accept streams until connection closes.
    while true {
        let sr = net.quic_accept_stream(conn, until_of(time.mono() + 5000000000));
        guard let s = sr else |_e| { break; }
        spawn handle_server_stream(s, uni_got, reset_got);
    }
    net.quic_close(conn, 0, "done");
    chan_send(done, true);
}

fn mux_worker(conn: rawptr, idx: int, out: chan[str]) {
    let dl = until_of(time.mono() + 5000000000);
    let sr = net.quic_open_stream(conn, 0);
    guard let s = sr else |e| { chan_send(out, "open: " + e); return; }
    let payload = to_bytes("mux-" + to_str(idx));
    let wr = write_all(s, payload, dl);
    guard let _w = wr else |e| { net.quic_stream_close(s); chan_send(out, "write: " + e); return; }
    let cr = net.quic_stream_conclude(s);
    guard let _c = cr else |e| { net.quic_stream_close(s); chan_send(out, "conclude: " + e); return; }
    let rr = read_all(s, dl);
    net.quic_stream_close(s);
    guard let resp = rr else |e| { chan_send(out, "read: " + e); return; }
    if resp != b"echo:" + payload {
        chan_send(out, "mismatch");
        return;
    }
    chan_send(out, "");
}

// Generate self-signed cert/key for localhost.
let prefix = "/tmp/slang_quic_test_" + to_str(time.mono());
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
    if e == "quic requires OpenSSL 3.5 or newer" {
        let cctx_r = net.quic_client_ctx(cert_path);
        guard let _c = cctx_r else |ce| {
            require(ce == "quic requires OpenSSL 3.5 or newer", "client fallback error");
            println("PASS quic_transport");
            exit(0);
        }
        fail("expected client_ctx fallback on OpenSSL < 3.5");
    }
    fail("quic_server_ctx: " + e);
}

let cctx_r = net.quic_client_ctx(cert_path);
guard let cctx = cctx_r else |e| { fail("quic_client_ctx: " + e); }

let lr = net.quic_listen("127.0.0.1", 0, sctx);
guard let listener = lr else |e| { fail("quic_listen: " + e); }
let port = net.quic_listener_port(listener);
require(port > 0, "ephemeral QUIC port > 0");

let ready: chan[bool] = make_chan(1);
let uni_got: chan[bytes] = make_chan(1);
let reset_got: chan[str] = make_chan(1);
let done: chan[bool] = make_chan(1);
spawn server_task(listener, ready, uni_got, reset_got, done);
let _ = chan_recv(ready);

let dl = until_of(time.mono() + 5000000000);
let dr = net.quic_dial("127.0.0.1", port, cctx, dl);
guard let conn = dr else |e| { fail("quic_dial: " + e); }
require(net.quic_alpn(conn) == "h3", "client ALPN should be h3, got: " + net.quic_alpn(conn));

// 1. Bidirectional stream echo + conclude/FIN
let s1r = net.quic_open_stream(conn, 0);
guard let s1 = s1r else |e| { fail("open bidi: " + e); }
require(!net.quic_stream_is_uni(s1), "bidi stream is_uni == false");
require(net.quic_stream_id(s1) >= 0, "valid stream id");
guard let _w1 = write_all(s1, b"hello quic", dl) else |e| { fail("write bidi: " + e); }
guard let _c1 = net.quic_stream_conclude(s1) else |e| { fail("conclude bidi: " + e); }
guard let resp1 = read_all(s1, dl) else |e| { fail("read bidi: " + e); }
net.quic_stream_close(s1);
require(resp1 == b"echo:hello quic", "bidi echo payload");

// 2. Unidirectional stream
let u1r = net.quic_open_stream(conn, 1);
guard let u1 = u1r else |e| { fail("open uni: " + e); }
require(net.quic_stream_is_uni(u1), "uni stream is_uni == true");
guard let _wu = write_all(u1, b"control-frame", dl) else |e| { fail("write uni: " + e); }
guard let _cu = net.quic_stream_conclude(u1) else |e| { fail("conclude uni: " + e); }
net.quic_stream_close(u1);
guard let uni_body = chan_recv(uni_got) else { fail("uni channel closed"); }
require(uni_body == b"control-frame", "uni stream payload");

// 3. Concurrent multiplexed bidirectional streams
let mux_ch: chan[str] = make_chan(8);
for i in 0..4 {
    spawn mux_worker(conn, i, mux_ch);
}
for _i in 0..4 {
    let res = chan_recv(mux_ch) ?? "closed";
    require(res == "", "mux worker: " + res);
}

// 4. Stream reset propagation (error code 268 = 0x10c)
let s_rst_r = net.quic_open_stream(conn, 0);
guard let s_rst = s_rst_r else |e| { fail("open reset stream: " + e); }
guard let _wr = write_all(s_rst, b"reset-me", dl) else |e| { fail("write reset: " + e); }
guard let _cr = net.quic_stream_conclude(s_rst) else |e| { fail("conclude reset: " + e); }
let rst_read = read_all(s_rst, dl);
net.quic_stream_close(s_rst);
if let _unexpected = rst_read {
    fail("expected stream reset error");
} else {
    let e = err_of(rst_read);
    require(strings.contains(e, "268") || strings.contains(e, "reset"),
            "expected stream reset 268, got: " + e);
}

// 5. Deadline timeout on accept_stream (server opens no streams)
let to_r = net.quic_accept_stream(conn, until_of(time.mono() + 30000000));
if let _unexpected_s = to_r {
    fail("expected accept_stream timeout");
} else {
    let e = err_of(to_r);
    require(e == "timeout", "expected timeout, got: " + e);
}

net.quic_close(conn, 0, "bye");
let _d = chan_recv(done);
net.quic_listener_close(listener);
let _r1 = os.remove(cert_path);
let _r2 = os.remove(key_path);
println("PASS quic_transport");
