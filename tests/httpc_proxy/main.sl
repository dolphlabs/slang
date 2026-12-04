// httpc proxy support: HTTP_PROXY / NO_PROXY, explicit set_proxy, Proxy-Authorization, and HTTPS CONNECT + H2.

import "net";
import "http2";
import "os";
import "time";
import "strings";
import "httpc";

fn die(msg: str) {
    println("FAIL " + msg);
    exit(1);
}

fn expect(got: str, want: str, what: str) {
    if got != want {
        die(what + ": got [" + got + "] want [" + want + "]");
    }
}

fn expect_int(got: int, want: int, what: str) {
    if got != want {
        die(what + ": got " + to_str(got) + " want " + to_str(want));
    }
}

fn clear_proxy_env() {
    os.unsetenv("http_proxy");
    os.unsetenv("HTTP_PROXY");
    os.unsetenv("https_proxy");
    os.unsetenv("HTTPS_PROXY");
    os.unsetenv("no_proxy");
    os.unsetenv("NO_PROXY");
}

gc struct ProxyStats {
    http_hits: int,
    connect_hits: int,
    direct_hits: int,
    lock: mutex,
}

fn bump_http(st: ProxyStats) {
    mutex_lock(st.lock);
    st.http_hits = st.http_hits + 1;
    mutex_unlock(st.lock);
}

fn bump_connect(st: ProxyStats) {
    mutex_lock(st.lock);
    st.connect_hits = st.connect_hits + 1;
    mutex_unlock(st.lock);
}

fn bump_direct(st: ProxyStats) {
    mutex_lock(st.lock);
    st.direct_hits = st.direct_hits + 1;
    mutex_unlock(st.lock);
}

fn find_head_end(b: bytes) -> int {
    let i = 0;
    while i + 3 < len(b) {
        if b[i] == 13 && b[i + 1] == 10 && b[i + 2] == 13 && b[i + 3] == 10 {
            return i;
        }
        i = i + 1;
    }
    return -1;
}

fn pipe_bytes(src: i32, dst: i32, done: chan[bool]) {
    let dl = until_of(time.mono() + 5000000000);
    while true {
        let rr = net.recv_until(src, 8192, dl);
        guard let buf = rr else { break; }
        if len(buf) == 0 { break; }
        let sr = net.send_until(dst, buf, dl);
        guard let _n = sr else { break; }
    }
    net.close(dst);
    chan_send(done, true);
}

fn serve_proxy_conn(fd: i32, st: ProxyStats, tls_port: int, reject_auth: bool) {
    let dl = until_of(time.mono() + 5000000000);
    let buf = b"";
    let sep = find_head_end(buf);
    while sep < 0 {
        let rr = net.recv_until(fd, 8192, dl);
        guard let g = rr else { net.close(fd); return; }
        if len(g) == 0 { net.close(fd); return; }
        buf = buf + g;
        sep = find_head_end(buf);
    }
    let raw = to_str(buf[0..sep]);
    let rest = buf[sep + 4..];
    let lines = strings.split(raw, "\r\n");
    let req_line = lines[0];
    let auth = "";
    let host = "";
    for l in lines {
        let ll = strings.to_lower(l);
        if strings.has_prefix(ll, "proxy-authorization:") {
            auth = strings.trim(strings.slice(l, len("proxy-authorization:"), len(l)));
        } else if strings.has_prefix(ll, "host:") {
            host = strings.trim(strings.slice(l, len("host:"), len(l)));
        }
    }

    if strings.has_prefix(req_line, "CONNECT ") {
        if reject_auth {
            let deny = "HTTP/1.1 407 Proxy Authentication Required\r\nContent-Length: 0\r\n\r\n";
            let _s = net.send_until(fd, to_bytes(deny), dl);
            net.close(fd);
            return;
        }
        bump_connect(st);
        let dr = net.dial_until("127.0.0.1", tls_port, dl);
        guard let up = dr else { net.close(fd); return; }
        let est = "HTTP/1.1 200 Connection Established\r\n\r\n";
        let sr = net.send_until(fd, to_bytes(est), dl);
        guard let _s = sr else { net.close(up); net.close(fd); return; }
        if len(rest) > 0 {
            let _f = net.send_until(up, rest, dl);
        }
        let d1: chan[bool] = make_chan(1);
        let d2: chan[bool] = make_chan(1);
        spawn pipe_bytes(fd, up, d1);
        spawn pipe_bytes(up, fd, d2);
        chan_recv(d1);
        chan_recv(d2);
        return;
    }

    bump_http(st);
    let body = "proxied|" + req_line + "|" + host + "|" + auth;
    let resp = "HTTP/1.1 200 OK\r\nContent-Length: " + to_str(len(body)) +
               "\r\nConnection: close\r\n\r\n" + body;
    let _s = net.send_until(fd, to_bytes(resp), dl);
    net.close(fd);
}

fn accept_proxy_loop(lfd: i32, st: ProxyStats, tls_port: int, reject_auth: bool,
                     stop: chan[bool]) {
    while true {
        let ar = net.accept(lfd);
        guard let fd = ar else {
            chan_send(stop, true);
            return;
        }
        spawn serve_proxy_conn(fd, st, tls_port, reject_auth);
    }
}

fn serve_direct_conn(fd: i32, st: ProxyStats) {
    let dl = until_of(time.mono() + 5000000000);
    let buf = b"";
    let sep = find_head_end(buf);
    while sep < 0 {
        let rr = net.recv_until(fd, 4096, dl);
        guard let g = rr else { net.close(fd); return; }
        if len(g) == 0 { net.close(fd); return; }
        buf = buf + g;
        sep = find_head_end(buf);
    }
    bump_direct(st);
    let body = "direct-origin";
    let resp = "HTTP/1.1 200 OK\r\nContent-Length: " + to_str(len(body)) +
               "\r\nConnection: close\r\n\r\n" + body;
    let _s = net.send_until(fd, to_bytes(resp), dl);
    net.close(fd);
}

fn accept_direct_loop(lfd: i32, st: ProxyStats, stop: chan[bool]) {
    while true {
        let ar = net.accept(lfd);
        guard let fd = ar else {
            chan_send(stop, true);
            return;
        }
        spawn serve_direct_conn(fd, st);
    }
}

fn h2_server_writer(t: http2.Transport, wch: chan[http2.WMsg], write_ns: int,
                    done: chan[bool]) {
    http2.writer_task(t, wch, write_ns);
    chan_send(done, true);
}

fn serve_tls_h2_conn(ssl: rawptr) {
    if !http2.alpn_is_h2(net.tls_alpn(ssl)) {
        net.tls_close(ssl);
        return;
    }
    let t = http2.transport_tls(ssl);
    let cn = http2.conn_new();
    let rd = http2.reader_new();
    let wch: chan[http2.WMsg] = make_chan(16);
    let wdone: chan[bool] = make_chan(1);
    let lim = http2.default_limits();
    let g = http2.gate(lim.max_concurrent);
    spawn h2_server_writer(t, wch, lim.write, wdone);

    let pr = http2.accept_preface(rd, t, wch,
                                  until_of(time.mono() + lim.handshake));
    guard let _ok = pr else {
        chan_close(wch);
        chan_recv(wdone);
        http2.tr_close(t);
        return;
    }
    while true {
        let rr = http2.read_request(cn, rd, t, wch, lim);
        guard let req = rr else {
            http2.gate_drain(g, lim.max_concurrent);
            chan_close(wch);
            chan_recv(wdone);
            http2.tr_close(t);
            return;
        }
        let extra: [http2.Header] = [
            http2.Header { name: "content-type", value: "text/plain" }
        ];
        chan_send(wch, http2.response_msg(req.stream, "200", extra,
                                          to_bytes("tunnel-h2:" + req.path)));
    }
}

fn accept_tls_h2_loop(lfd: i32, sctx: rawptr, stop: chan[bool]) {
    while true {
        let ar = net.tls_accept(lfd, sctx);
        guard let ssl = ar else {
            chan_send(stop, true);
            return;
        }
        spawn serve_tls_h2_conn(ssl);
    }
}

fn main() {
    clear_proxy_env();

    let sc = net.tls_server_ctx("tests/tls/cert.pem", "tests/tls/key.pem");
    guard let sctx = sc else let e = err_of(sc) { die("tls ctx: " + e); }
    let ar = net.tls_ctx_alpn(sctx, "h2,http/1.1");
    guard let _a = ar else let e = err_of(ar) { die("alpn: " + e); }

    let tl = net.listen(0);
    guard let tls_lfd = tl else let e = err_of(tl) { die("listen tls: " + e); }
    let tp = net.port(tls_lfd);
    guard let tls_port = tp else let e = err_of(tp) { die("port tls: " + e); }

    let dl_lfd_r = net.listen(0);
    guard let direct_lfd = dl_lfd_r else let e = err_of(dl_lfd_r) { die("listen direct: " + e); }
    let dp = net.port(direct_lfd);
    guard let direct_port = dp else let e = err_of(dp) { die("port direct: " + e); }

    let pl = net.listen(0);
    guard let proxy_lfd = pl else let e = err_of(pl) { die("listen proxy: " + e); }
    let pp = net.port(proxy_lfd);
    guard let proxy_port = pp else let e = err_of(pp) { die("port proxy: " + e); }

    let rl = net.listen(0);
    guard let reject_lfd = rl else let e = err_of(rl) { die("listen reject: " + e); }
    let rp = net.port(reject_lfd);
    guard let reject_port = rp else let e = err_of(rp) { die("port reject: " + e); }

    let st = ProxyStats { http_hits: 0, connect_hits: 0, direct_hits: 0, lock: make_mutex() };
    let s1: chan[bool] = make_chan(1);
    let s2: chan[bool] = make_chan(1);
    let s3: chan[bool] = make_chan(1);
    let s4: chan[bool] = make_chan(1);
    spawn accept_tls_h2_loop(tls_lfd, sctx, s1);
    spawn accept_direct_loop(direct_lfd, st, s2);
    spawn accept_proxy_loop(proxy_lfd, st, tls_port, false, s3);
    spawn accept_proxy_loop(reject_lfd, st, tls_port, true, s4);

    let dl = until_of(time.mono() + 5000000000);
    let c = httpc.new_client();

    // 1. HTTP_PROXY with credentials via environment
    os.setenv("HTTP_PROXY", "http://alice:s3cr3t@127.0.0.1:" + to_str(proxy_port));
    let origin_url = "http://127.0.0.1:" + to_str(direct_port) + "/hello?x=1";
    let r1 = c.get(origin_url, dl);
    guard let resp1 = r1 else let e = err_of(r1) { die("http proxy: " + e); }
    expect(to_str(resp1.body),
           "proxied|GET " + origin_url + " HTTP/1.1|127.0.0.1:" + to_str(direct_port) + "|Basic YWxpY2U6czNjcjN0",
           "http forward proxy");
    expect_int(st.http_hits, 1, "proxy http hits");
    println("http env proxy ok");

    // 2. NO_PROXY bypasses HTTP_PROXY
    os.setenv("NO_PROXY", "127.0.0.1:" + to_str(direct_port));
    let r2 = c.get(origin_url, dl);
    guard let resp2 = r2 else let e = err_of(r2) { die("no_proxy: " + e); }
    expect(to_str(resp2.body), "direct-origin", "no_proxy direct");
    expect_int(st.http_hits, 1, "proxy skipped by NO_PROXY");
    expect_int(st.direct_hits, 1, "direct origin hit");
    println("no_proxy ok");

    // 3. disable_proxy ignores HTTP_PROXY even after clearing NO_PROXY
    os.unsetenv("NO_PROXY");
    c.disable_proxy();
    let r3 = c.get(origin_url, dl);
    guard let resp3 = r3 else let e = err_of(r3) { die("disable_proxy: " + e); }
    expect(to_str(resp3.body), "direct-origin", "disable_proxy direct");
    expect_int(st.direct_hits, 2, "direct hits after disable_proxy");
    clear_proxy_env();
    println("disable_proxy ok");

    // 4. Explicit set_proxy HTTPS CONNECT tunnel + ALPN HTTP/2 + H2 connection reuse
    // ("bob:pw%401" -> "bob:pw@1" base64 = Ym9iOnB3QDE=)
    c.set_proxy("http://bob:pw%401@127.0.0.1:" + to_str(proxy_port));
    let req4 = httpc.new_request("GET", "https://localhost:" + to_str(tls_port) + "/t1");
    req4.ca_path = "tests/tls/cert.pem";
    let r4 = c.send(req4, dl);
    guard let resp4 = r4 else let e = err_of(r4) { die("connect t1: " + e); }
    expect(resp4.proto, "HTTP/2", "tunnel h2 proto");
    expect(to_str(resp4.body), "tunnel-h2:/t1", "tunnel h2 body");
    expect_int(st.connect_hits, 1, "connect count 1");

    let req5 = httpc.new_request("GET", "https://localhost:" + to_str(tls_port) + "/t2");
    req5.ca_path = "tests/tls/cert.pem";
    let r5 = c.send(req5, dl);
    guard let resp5 = r5 else let e = err_of(r5) { die("connect t2: " + e); }
    expect(resp5.proto, "HTTP/2", "tunnel h2 proto 2");
    expect(to_str(resp5.body), "tunnel-h2:/t2", "tunnel h2 body 2");
    expect_int(st.connect_hits, 1, "tunnel h2 pooled");
    println("connect h2 tunnel ok");

    // 5. CONNECT failure (407 Proxy Authentication Required)
    let c2 = httpc.new_client();
    c2.set_proxy("http://127.0.0.1:" + to_str(reject_port));
    let req6 = httpc.new_request("GET", "https://localhost:" + to_str(tls_port) + "/deny");
    req6.ca_path = "tests/tls/cert.pem";
    let r6 = c2.send(req6, dl);
    if let _ok = r6 { die("expected 407 failure"); }
    if !strings.contains(err_of(r6), "407") {
        die("expected 407 in error, got: " + err_of(r6));
    }
    println("connect 407 ok");

    c.close_idle();
    c2.close_idle();
    clear_proxy_env();
    net.close(tls_lfd);
    net.close(direct_lfd);
    net.close(proxy_lfd);
    net.close(reject_lfd);
    chan_recv(s1);
    chan_recv(s2);
    chan_recv(s3);
    chan_recv(s4);
}

main();
