// A TLS connection survives an unrelated OpenSSL error on its thread.
//
// OpenSSL keeps failures in a per-thread queue, and SSL_get_error reads
// that queue: with something old left in it, a read that is only waiting
// for the peer is reported as a fatal error. Green tasks share threads,
// so one task's bad certificate used to drop another task's connection.
// Each server here fails to load a certificate, then at once waits for a
// client that has not spoken yet. OpenSSL 3.0 (Ubuntu 24.04) showed it.

import "net";
import "time";

fn soon() -> until {
    return until_of(time.mono() + 5000000000);
}

fn die(msg: str) {
    println("FAIL " + msg);
    exit(1);
}

fn leave_an_error() {
    let r: result[rawptr, str] = net.tls_server_ctx("tests/tls/no-such.pem",
                                                    "tests/tls/key.pem");
    if let _ctx = r { die("loaded a certificate that is not there"); }
}

fn net_echo(fd: i32, ctx: rawptr) {
    let r: result[rawptr, str] = net.tls_accept(fd, ctx);
    guard let c = r else |e| { println("net accept: " + e); return; }
    for i in 0..5 {
        leave_an_error();
        let got: result[bytes, str] = net.tls_recv_until(c, 64, soon());
        guard let b = got else |e| { println("net recv: " + e); break; }
        let _s = net.tls_send(c, b);
    }
    net.tls_close(c);
}

fn link_echo(ln: link, ctx: rawptr) {
    let l = ln;
    guard let c = l.accept(soon()) else { die("link accept"); }
    guard let _h = c.tls_accept(ctx, soon()) else { die("link handshake"); }
    let a = arena_new(64);
    let buf = a.wire(64);
    for i in 0..5 {
        leave_an_error();
        guard let n = c.recv(buf, soon()) else |e| { println("link recv: " + to_str(e)); return; }
        let _s = c.send(buf[0..n], soon());
    }
}

fn talk(name: str, port: int, ctx: rawptr) {
    let r: result[rawptr, str] = net.tls_dial("localhost", port, ctx);
    guard let c = r else |e| { die(name + " dial: " + e); }
    let echoed = 0;
    for i in 0..5 {
        time.sleep(20000000);           // the server is waiting by now
        let _s = net.tls_send(c, b"hello");
        let got: result[bytes, str] = net.tls_recv_until(c, 64, soon());
        guard let b = got else { break; }
        if len(b) == 0 { break; }
        echoed += 1;
    }
    net.tls_close(c);
    println(name + " echoed " + to_str(echoed));
}

let sr: result[rawptr, str] = net.tls_server_ctx("tests/tls/cert.pem", "tests/tls/key.pem");
guard let server = sr else { die("server ctx"); }
let cr: result[rawptr, str] = net.tls_client_ctx("tests/tls/cert.pem");
guard let client = cr else { die("client ctx"); }

guard let fd = net.listen(0) else { die("listen"); }
spawn net_echo(fd, server);
guard let net_port = net.port(fd) else { die("port"); }
talk("net", net_port, client);

guard let ln = link_listen(0) else { die("link listen"); }
let port = ln.port();
spawn link_echo(ln, server);
talk("link", port, client);
