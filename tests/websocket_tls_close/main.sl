// websocket over TLS, closed by one task while another waits in recv.
// Closing must not free the TLS session under the reader: the reader is
// woken, reports the close, and frees it. Many tasks at once, against a
// server in the same program, so a socket closed twice would also break
// a connection another task has just opened.

import "crypto";
import "fs";
import "encoding";
import "websocket";
import "net";
import "os";
import "strings";
import "time";
import "x509";

fn soon() -> until {
    return until_of(time.mono() + 10000000000);
}

fn put(c: &mut link, s: str) -> bool {
    let data = to_bytes(s);
    let a = arena_new(len(data) + 64);
    let out = a.wire(len(data));
    for i in 0..len(data) {
        out[i] = data[i];
    }
    let r = c.send(out, soon());
    guard let _n = r else { return false; }
    return true;
}

fn serve_one(c: link, ctx: rawptr, fails: chan[str]) {
    let mc = c;
    let hr = mc.tls_accept(ctx, soon());
    guard let _h = hr else let e = err_of(hr) {
        chan_send(fails, "server: handshake: " + to_str(e));
        return;
    }
    let a = arena_new(8192);
    let buf = a.wire(4096);
    let have = "";
    while !strings.contains(have, "\r\n\r\n") {
        let r = mc.recv(buf, soon());
        guard let n = r else { return; }
        if n == 0 {
            return;
        }
        have = have + to_str(to_bytes(buf[0..n]));
    }
    let rest = strings.split(have, "Sec-WebSocket-Key: ")[1];
    let key = strings.split(rest, "\r\n")[0];
    put(&mut mc, "HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\nConnection: Upgrade\r\nSec-WebSocket-Accept: " +
        encoding.base64_encode(crypto.sha1(to_bytes(key + "258EAFA5-E914-47DA-95CA-C5AB0DC85B11"))) + "\r\n\r\n");
    while true {
        let r = mc.recv(buf, soon());
        guard let n = r else { return; }
        if n == 0 {
            return;
        }
    }
}

fn server(ln: link, ctx: rawptr, total: int, fails: chan[str]) {
    let l = ln;
    for _i in 0..total {
        let ar = l.accept(soon());
        guard let c = ar else let e = err_of(ar) {
            chan_send(fails, "server: accept: " + to_str(e));
            continue;
        }
        spawn serve_one(c, ctx, fails);
    }
}

// What recv says when the connection is closed under it. The deadline is
// far off: reaching it means the close did not wake the reader.
fn reader(c: websocket.Conn, said: chan[str]) {
    let r = websocket.recv(c, soon());
    if let _m = r {
        chan_send(said, "no error");
    } else let e = err_of(r) {
        chan_send(said, e);
    }
}

fn churn(url: str, ca: str, rounds: int, fails: chan[str], done: chan[int]) {
    let ok_n = 0;
    for i in 0..rounds {
        let o = websocket.options();
        o.ca_path = ca;
        let r = websocket.dial_with(url, o, soon());
        guard let c = r else let e = err_of(r) {
            chan_send(fails, "client: " + e);
            continue;
        }
        let said: chan[str] = make_chan(1);
        spawn reader(c, said);
        time.sleep((i % 5) * 20000);
        websocket.close_now(c);
        let e = chan_recv(said) ?? "";
        if e != "websocket: closed" {
            chan_send(fails, "recv: " + e);
            continue;
        }
        ok_n += 1;
    }
    chan_send(done, ok_n);
}

fn write_file(path: str, text: str) {
    let cr = fs.create(path);
    guard let fd = cr else let e = err_of(cr) { panic("create " + path + ": " + e); }
    fs.write(fd as int, to_bytes(text));
    fs.close(fd as int);
}

let dir = os.tmpdir() + "/slang_websocket_tls_close_" + to_str(os.pid());
fs.mkdir(dir);
let kr = crypto.rsa_generate(2048);
guard let key = kr else let e = err_of(kr) { panic(e); }
let cr = x509.self_signed(key, x509.Request { common_name: "localhost", dns_names: ["localhost"], ip_addrs: [] }, 1);
guard let cert = cr else let e = err_of(cr) { panic(e); }
write_file(dir + "/key.pem", key);
write_file(dir + "/cert.pem", cert);
let sr: result[rawptr, str] = net.tls_server_ctx(dir + "/cert.pem", dir + "/key.pem");
guard let ctx = sr else let e = err_of(sr) { panic("server ctx: " + e); }

let tasks = 8;
let rounds = 150;
let lr = link_listen(0);
guard let ln = lr else let e = err_of(lr) { panic("listen: " + to_str(e)); }
let port = ln.port();
let fails: chan[str] = make_chan(tasks * rounds * 2 + 8);
let done: chan[int] = make_chan(tasks);
spawn server(ln, ctx, tasks * rounds, fails);
for _t in 0..tasks {
    spawn churn("wss://localhost:" + to_str(port) + "/", dir + "/cert.pem", rounds, fails, done);
}
let connected = 0;
for _t in 0..tasks {
    connected += chan_recv(done) ?? 0;
}
let failed = 0;
let first = "";
// Server tasks finish their last connection after the clients return.
time.sleep(300000000);
while true {
    let got = false;
    select {
        case let f = chan_recv(fails) {
            if failed == 0 {
                first = f ?? "";
            }
            failed += 1;
            got = true;
        }
        default { }
    }
    if !got {
        break;
    }
}
os.remove(dir + "/key.pem");
os.remove(dir + "/cert.pem");
os.remove(dir);
println("connected and closed " + to_str(connected) + " of " + to_str(tasks * rounds));
if failed > 0 {
    println("failures: " + to_str(failed) + ", first: " + first);
}
