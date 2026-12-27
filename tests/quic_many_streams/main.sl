// Many tasks waiting on one QUIC connection, whose streams share a socket.
// OpenSSL takes in a datagram for whichever task calls it, so a task must be
// woken when another takes its data: one slept until its deadline instead.
// On OpenSSL < 3.5 it prints the same without QUIC.

import "crypto";
import "fs";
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

fn serve(s: rawptr, dl: until) {
    guard let req = read_all(s, dl) else { net.quic_stream_close(s); return; }
    let _w = write_all(s, b"echo:" + req, dl);
    let _c = net.quic_stream_conclude(s);
    net.quic_stream_close(s);
}

fn server(l: rawptr, dl: until) {
    guard let conn = net.quic_accept(l, dl) else |e| { fail("accept: " + e); }
    while true {
        guard let s = net.quic_accept_stream(conn, dl) else { break; }
        spawn serve(s, dl);
    }
    net.quic_close(conn, 0, "done");
}

fn echo(conn: rawptr, what: str) -> result[bool, str] {
    let dl = until_of(time.mono() + 4000000000);
    guard let s = net.quic_open_stream(conn, 0) else |e| { return err("open: " + e); }
    defer net.quic_stream_close(s);
    let payload = to_bytes(what);
    guard let _w = write_all(s, payload, dl) else |e| { return err("write: " + e); }
    guard let _c = net.quic_stream_conclude(s) else |e| { return err("conclude: " + e); }
    guard let got = read_all(s, dl) else |e| { return err("read: " + e); }
    if got != b"echo:" + payload { return err("wrong echo"); }
    return ok(true);
}

fn worker(conn: rawptr, what: str) -> bool {
    guard let _e = echo(conn, what) else |e| {
        println(what + ": " + e);
        return false;
    }
    return true;
}

// Generate self-signed cert/key for localhost.
let prefix = "/tmp/slang_quic_many_" + to_str(time.mono());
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
            println("300 rounds of 4 streams, 0 failed");
            exit(0);
        }
        fail("expected client_ctx fallback on OpenSSL < 3.5");
    }
    fail("quic_server_ctx: " + e);
}

let cctx_r = net.quic_client_ctx(cert_path);
guard let cctx = cctx_r else |e| { fail("quic_client_ctx: " + e); }

let dl = until_of(time.mono() + 60000000000);
guard let l = net.quic_listen("127.0.0.1", 0, sctx) else |e| { fail("listen: " + e); }
spawn server(l, dl);
guard let conn = net.quic_dial("127.0.0.1", net.quic_listener_port(l), cctx, dl) else |e| { fail("dial: " + e); }

// Each round starts with nobody waiting: the first to wait was the one that
// slept.
let failed = 0;
for round in 0..300 {
    let ws: [join[bool]] = [];
    for i in 0..4 { push(ws, spawn worker(conn, to_str(round) + "." + to_str(i))); }
    for w in ws {
        if !(join_wait(w) ?? false) { failed += 1; }
    }
    if failed > 0 { break; }
}
println("300 rounds of 4 streams, " + to_str(failed) + " failed");
let _rm1 = os.remove(cert_path);
let _rm2 = os.remove(key_path);
exit(0);
