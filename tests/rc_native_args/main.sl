// A native that needs an argument after its call copies it.
//
// The caller releases a temporary argument as soon as the call returns, and
// a shared one may be replaced by another task, so a native that kept the
// pointer (a bound SQL parameter, a TLS context's ALPN list, a compiled
// pattern) would read freed memory later. Four tasks at once hand each such
// native values built for the call, plus values all four share, take the
// memory back with other text, and only then use what the native was given.
// The natives that keep nothing are in tests/rc_natives. Run under
// AddressSanitizer by tests/sanitize.sh and --mem-verify by tests/leaks.sh.

import "crypto";
import "encoding";
import "fs";
import "net";
import "os";
import "proc";
import "regex";
import "sql";
import "strings";
import "time";

gc struct Shared {
    word: str,
    blob: bytes,
    cert: str,
    key: str,
}

fn soon() -> until {
    return until_of(time.mono() + 20000000000);
}

fn s(x: str) -> str {
    return strings.from_bytes(to_bytes(x), 0, len(x));
}

fn read_file(path: str) -> str {
    guard let fd = fs.open(path) else |e| { panic(e); }
    guard let b = fs.read(fd, 65536) else |e| { panic(e); }
    let _c = fs.close(fd);
    return to_str(b);
}

// Take the memory a value freed too early would have left behind.
fn churn() -> int {
    let xs: [str] = [];
    for n in 1..80 {
        push(xs, strings.repeat("~", n));
    }
    return len(xs);
}

// bound parameters are read by step, a statement's text by reset and step
fn sql_params(id: int, sh: Shared) -> str {
    guard let db = sql.open(s(":memory:")) else |e| { return e; }
    let _t = sql.exec(db, s("create table t (a text, b blob, c text)"));
    guard let ins = sql.prepare(db, s("insert into t values (?, ?, ?)")) else |e| { return e; }
    for i in 0..3 {
        sql.bind_text(ins, 1, "text-" + to_str(id * 10 + i));
        sql.bind_blob(ins, 2, to_bytes("blob-" + to_str(i)));
        sql.bind_text(ins, 3, sh.word);
        churn();
        if let _done = sql.step(ins) { } else |e| { return e; }
        sql.reset(ins);
    }
    sql.finalize(ins);
    guard let q = sql.prepare(db, s("select a, b, c from t where c = ? order by a")) else |e| { return e; }
    sql.bind_text(q, 1, s("shared word"));
    churn();
    let out: [str] = [];
    while sql.step(q) ?? false {
        let a = sql.col_text(q, 0);
        let b = sql.col_blob(q, 1);
        let c = sql.col_text(q, 2);
        push(out, a + "/" + to_str(b) + "/" + c + "/" + sql.col_name(q, 0));
    }
    // the values are the program's own: they outlive the row and the handle
    sql.finalize(q);
    sql.close(db);
    churn();
    let want: [str] = [];
    for i in 0..3 {
        push(want, "text-" + to_str(id * 10 + i) + "/blob-" + to_str(i) + "/shared word/a");
    }
    if strings.join(out, ",") != strings.join(want, ",") {
        return "sql: " + strings.join(out, ",");
    }
    return "ok";
}

fn pattern(id: int, sh: Shared) -> str {
    guard let re = regex.compile("^" + sh.word + to_str(id) + "$") else |e| { return e; }
    churn();
    let hit = regex.is_match(re, sh.word + to_str(id));
    let miss = regex.is_match(re, sh.word);
    regex.free(re);
    if !hit || miss {
        return "regex";
    }
    return "ok";
}

fn environment(id: int, sh: Shared) -> str {
    let name = "SLANG_RC_NATIVE_ARGS_" + to_str(id);
    os.setenv(s(name), "value " + to_str(id));
    churn();
    let found = 0;
    for v in os.environ() {
        if v == name + "=value " + to_str(id) {
            found += 1;
        }
    }
    if found != 1 {
        return "environ: " + to_str(found);
    }
    let got = proc.getenv(s(name)) ?? "";
    os.unsetenv(s(name));
    if got != "value " + to_str(id) {
        return "setenv: " + got;
    }
    return "ok";
}

fn child(id: int, sh: Shared) -> str {
    guard let pid = proc.spawn([s("/bin/sh"), s("-c"), "test \"$W\" = \"" + sh.word + "\" && exit " + to_str(id + 3)],
                               ["W=" + sh.word], s(""), 0) else |e| { return e; }
    churn();
    guard let code = proc.wait(pid, soon()) else |e| { return e; }
    if code != id + 3 {
        return "child: " + to_str(code);
    }
    return "ok";
}

fn tls_serve(fd: i32, ctx: rawptr) {
    guard let c = net.tls_accept(fd, ctx) else { return; }
    guard let got = net.tls_recv_until(c, 64, soon()) else { return; }
    let _s = net.tls_send_until(c, got + to_bytes(" " + net.tls_alpn(c)), soon());
    net.tls_close(c);
}

// everything a context is told is used by a later handshake
fn tls_context(id: int, sh: Shared) -> str {
    guard let sctx = net.tls_server_ctx(s("tests/tls/cert.pem"), s("tests/tls/key.pem")) else |e| { return e; }
    guard let _a = net.tls_ctx_use_cert_pem(sctx, sh.cert + "\n", s(sh.key)) else |e| { return e; }
    guard let _b = net.tls_ctx_set_sni_pem(sctx, s("localhost"), sh.cert, sh.key) else |e| { return e; }
    guard let _c = net.tls_ctx_alpn(sctx, "p" + to_str(id) + ",other") else |e| { return e; }
    guard let _d = net.tls_ctx_ciphers(sctx, s("ECDHE+AESGCM"), s("TLS_AES_128_GCM_SHA256")) else |e| { return e; }
    guard let cctx = net.tls_client_ctx(s("tests/tls/cert.pem")) else |e| { return e; }
    guard let _f = net.tls_ctx_alpn(cctx, s("none,p") + to_str(id)) else |e| { return e; }
    churn();
    guard let lfd = net.listen(0) else |e| { return e; }
    guard let port = net.port(lfd) else |e| { return e; }
    spawn tls_serve(lfd, sctx);
    guard let c = net.tls_dial_until(s("localhost"), port, cctx, soon()) else |e| { return "dial: " + e; }
    let _s = net.tls_send_until(c, sh.blob, soon());
    guard let got = net.tls_recv_until(c, 64, soon()) else |e| { return "recv: " + e; }
    let suite = net.tls_cipher(c);
    net.tls_close(c);
    net.close(lfd);
    net.tls_ctx_free(cctx);
    net.tls_ctx_free(sctx);
    if to_str(got) != to_str(sh.blob) + " p" + to_str(id) || suite != "TLS_AES_128_GCM_SHA256" {
        return "tls: " + to_str(got) + " " + suite;
    }
    return "ok";
}

fn drain(fd: i32, want: int, out: chan[int]) {
    let n = 0;
    while n < want {
        guard let b = net.recv_until(fd, 65536, soon()) else { break; }
        if len(b) == 0 { break; }
        n += len(b);
    }
    chan_send(out, n);
}

// a call that parks, or runs on another thread, holds its temporaries
// until it is done
fn parked(id: int, sh: Shared) -> str {
    guard let pair = net.unix_pair() else |e| { return e; }
    let out: chan[int] = make_chan(1);
    spawn drain(pair[1], 2000000, out);
    guard let _n = net.send_until(pair[0], strings.bytes_zero(2000000), soon()) else |e| { return e; }
    let n = chan_recv(out) ?? 0;
    net.close(pair[0]);
    net.close(pair[1]);
    let salt = "0123456789abcde";
    let one = crypto.scrypt(to_bytes(sh.word + "!"), to_bytes(salt + to_str(id)), 1024, 1, 1, 32) ?? b"";
    let two = crypto.scrypt(to_bytes(sh.word + "!"), to_bytes(salt + to_str(id)), 1024, 1, 1, 32) ?? b"a";
    if n != 2000000 || one != two {
        return "parked: " + to_str(n) + " " + encoding.hex_encode(one);
    }
    return "ok";
}

fn watching(dir: str) -> str {
    let _m = fs.mkdir(dir);
    guard let w = os.watch(s(dir), [s("ignored.txt"), s(".git")]) else |e| { return e; }
    churn();
    for name in ["ignored.txt", "seen.txt"] {
        guard let fd = fs.create(dir + "/" + name) else |e| { return e; }
        let _w = fs.write(fd, b"x");
        let _c = fs.close(fd);
    }
    let said = "nothing seen";
    let end = soon();
    while said == "nothing seen" {
        guard let paths = os.watch_next(w, end) else |e| { said = e; break; }
        for p in paths {
            if p == "ignored.txt" { said = "saw an excluded file"; break; }
            if p == "seen.txt" { said = "ok"; }
        }
    }
    let _c = os.watch_close(w);
    for name in ["ignored.txt", "seen.txt"] {
        let _r = os.remove(dir + "/" + name);
    }
    let _r = os.remove(dir);
    return said;
}

fn all_tasks(name: str, run: fn(int, Shared) -> str, sh: Shared) {
    let js: [join[str]] = [];
    for id in 0..4 {
        push(js, spawn run(id, sh));
    }
    let said = "ok";
    for j in js {
        let r = join_wait(j) ?? "panicked";
        if r != "ok" { said = r; }
    }
    println(name + " " + said);
}

let sh = Shared {
    word: s("shared word"), blob: to_bytes("shared blob"),
    cert: read_file("tests/tls/cert.pem"), key: read_file("tests/tls/key.pem"),
};
all_tasks("sql", sql_params, sh);
all_tasks("regex", pattern, sh);
all_tasks("setenv", environment, sh);
all_tasks("spawn", child, sh);
all_tasks("tls", tls_context, sh);
all_tasks("parked", parked, sh);
println("watch " + watching(os.tmpdir() + "/slang_rc_native_args_" + to_str(os.pid())));
