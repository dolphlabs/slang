// One connection used by many tasks at once: each call takes its turn, but
// what a call hands back -- a server setting, the server's error -- is a
// string the next call replaces. Read without the connection's lock it could
// be freed by then. Connections made at once from one Config share its TLS
// context, which the first of them makes. The server is a script, so no
// database is needed.
import "pg";
import "net";
import "time";
import "strings";

fn soon() -> until {
    return until_of(time.mono() + 20000000000);
}

fn be32(n: int) -> bytes {
    return to_be(n)[4..];
}

fn cstr(s: str) -> bytes {
    return to_bytes(s) + b"\x00";
}

fn msg(typ: int, body: bytes) -> bytes {
    return to_be(typ)[7..] + be32(len(body) + 4) + body;
}

fn rd32(b: bytes, at: int) -> int {
    return (b[at] << 24) | (b[at + 1] << 16) | (b[at + 2] << 8) | b[at + 3];
}

gc struct Peer {
    fd: i32,
    buf: bytes,
}

gc struct Got {
    typ: int,
    body: bytes,
}

fn need(p: Peer, n: int) -> bool {
    while len(p.buf) < n {
        let rr = net.recv_until(p.fd, 65536, soon());
        guard let b = rr else {
            return false;
        }
        if len(b) == 0 {
            return false;
        }
        p.buf = p.buf + b;
    }
    return true;
}

fn next(p: Peer) -> Got {
    if !need(p, 5) {
        return Got { typ: -1, body: b"" };
    }
    let n = rd32(p.buf, 1);
    if !need(p, 1 + n) {
        return Got { typ: -1, body: b"" };
    }
    let g = Got { typ: p.buf[0], body: p.buf[5..1 + n] };
    p.buf = p.buf[1 + n..];
    return g;
}

fn startup(p: Peer) -> bytes {
    if !need(p, 4) {
        return b"";
    }
    let n = rd32(p.buf, 0);
    if !need(p, n) {
        return b"";
    }
    let b = p.buf[..n];
    p.buf = p.buf[n..];
    return b;
}

fn error_msg(code: str, text: str) -> bytes {
    return msg(69, b"S" + cstr("ERROR") + b"V" + cstr("ERROR") + b"C" +
               cstr(code) + b"M" + cstr(text) + b"\x00");
}

fn setting(i: int) -> bytes {
    return msg(83, cstr("search_path") + cstr("schema-" + to_str(i % 9)));
}

// Answers every query with a new setting and an error that names it.
fn serve(lfd: i32) {
    let ar = net.accept(lfd);
    guard let fd = ar else { return; }
    let p = Peer { fd: fd, buf: b"" };
    let _s = startup(p);
    net.send(fd, msg(82, be32(0)) + setting(0) + msg(90, b"I"));
    let i = 0;
    while true {
        let g = next(p);
        if g.typ == -1 || g.typ == 88 { break; }
        if g.typ != 81 && g.typ != 83 { continue; }   // Query, Sync
        i = i + 1;
        net.send(fd, setting(i) + error_msg("42P01", "no table t" + to_str(i % 7)) + msg(90, b"I"));
    }
    net.close(fd);
}

fn why(r: result[bool, str]) -> str {
    guard let _a = r else let e = err_of(r) { return e; }
    return "it worked";
}

fn ask(c: pg.Conn, n: int, done: chan[int]) {
    let odd = 0;
    for i in 0..n {
        let e = "";
        if i % 2 == 0 {
            let r = pg.copy_in_start(c, "COPY t FROM STDIN", soon());
            e = why(r);
        } else {
            let r = pg.copy_out_start(c, "COPY t TO STDOUT", soon());
            e = why(r);
        }
        if !strings.contains(e, "no table t") { odd = odd + 1; }
    }
    chan_send(done, odd);
}

fn look(c: pg.Conn, n: int, done: chan[int]) {
    let odd = 0;
    for _ in 0..n {
        let v = pg.server_param(c, "search_path") ?? "";
        if !strings.has_prefix(v, "schema-") || len(v) != 8 { odd = odd + 1; }
    }
    chan_send(done, odd);
}

// Says yes to TLS and hangs up: the client has made its context by then.
fn hang_up(lfd: i32, n: int) {
    for _ in 0..n {
        let ar = net.accept(lfd);
        guard let fd = ar else { return; }
        let p = Peer { fd: fd, buf: b"" };
        let _s = startup(p);
        net.send(fd, b"S");
        net.close(fd);
    }
}

fn dial(cfg: pg.Config, done: chan[int]) {
    let r = pg.connect_config(cfg, soon());
    guard let c = r else { chan_send(done, 0); return; }
    pg.close(c);
    chan_send(done, 1);
}

fn bound(lfd: i32) -> int {
    let r = net.port(lfd);
    guard let port = r else |e| { panic(e); }
    return port as int;
}

let lr = net.listen(0);
guard let lfd = lr else |e| { panic(e); }
spawn serve(lfd);
let cr = pg.connect("postgres://u@127.0.0.1:" + to_str(bound(lfd)) + "/db?sslmode=disable", soon());
guard let c = cr else |e| { panic(e); }
let done: chan[int] = make_chan(8);
for _ in 0..4 { spawn ask(c, 1500, done); }
for _ in 0..4 { spawn look(c, 60000, done); }
let odd = 0;
for _ in 0..8 { odd = odd + (chan_recv(done) ?? 1); }
pg.close(c);
println("unexpected answers: " + to_str(odd));

let tr = net.listen(0);
guard let tfd = tr else |e| { panic(e); }
let ur = pg.parse_url("postgres://u@127.0.0.1:" + to_str(bound(tfd)) + "/db?sslmode=require");
guard let cfg = ur else |e| { panic(e); }
spawn hang_up(tfd, 8);
for _ in 0..8 { spawn dial(cfg, done); }
let open = 0;
for _ in 0..8 { open = open + (chan_recv(done) ?? 1); }
println("connected without TLS: " + to_str(open));
