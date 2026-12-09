// Streaming reverse proxy over unified TLS (ALPN h2 + http/1.1) via
// httpc.ReverseProxy + http2.serve_tls.

import "http";
import "http2";
import "httpc";
import "net";
import "strings";
import "time";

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

gc struct UpState {
    gate: chan[bool],
    lock: mutex,
    accepts: int,
}

fn bump_up(st: UpState) {
    mutex_lock(st.lock);
    st.accepts = st.accepts + 1;
    mutex_unlock(st.lock);
}

fn send_all_fd(fd: i32, data: bytes, dl: until) -> bool {
    let sr = net.send_until(fd, data, dl);
    guard let _n = sr else {
        return false;
    }
    return true;
}

fn handle_h1_upstream_conn(fd: i32, st: UpState) {
    let dl = until_of(time.mono() + 10000000000);
    let buf = b"";
    while true {
        let parsed: opt[http.Request] = none;
        while true {
            let pr = http.parse_stream(buf, 16777216);
            guard let oinc = pr else let e = err_of(pr) {
                die("upstream parse: " + e);
            }
            if let inc = oinc {
                buf = buf[inc.filled..];
                parsed = some(inc.req);
                break;
            }
            let rr = net.recv_until(fd, 16384, dl);
            guard let chunk = rr else {
                net.close(fd);
                return;
            }
            if len(chunk) == 0 {
                net.close(fd);
                return;
            }
            buf = buf + chunk;
        }
        guard let req = parsed else {
            net.close(fd);
            return;
        }

        if strings.has_prefix(req.path, "/api/hello") {
            let pairs = http.header_pairs(req);
            for kv in pairs {
                let nm = kv[0];
                if nm == "connection" || nm == "keep-alive" ||
                   nm == "proxy-authorization" || nm == "proxy-connection" ||
                   nm == "upgrade" || nm == "te" || nm == "x-custom-hop" {
                    die("hop-by-hop header leaked to upstream: " + nm + "=" + kv[1]);
                }
            }
            let xff = http.header_or(req, "x-forwarded-for", "");
            let xfp = http.header_or(req, "x-forwarded-proto", "");
            let xfh = http.header_or(req, "x-forwarded-host", "");
            let keep_h = http.header_or(req, "x-keep-me", "");
            let body = req.path + "|" + xfp + "|" + xff + "|" + xfh + "|" + keep_h;
            let resp = "HTTP/1.1 200 OK\r\n" +
                       "Connection: keep-alive, x-resp-hop\r\n" +
                       "Keep-Alive: timeout=10\r\n" +
                       "Upgrade: websocket\r\n" +
                       "Proxy-Authenticate: Basic realm=\"x\"\r\n" +
                       "X-Resp-Hop: secret-hop\r\n" +
                       "X-Upstream-Keep: ok\r\n" +
                       "Set-Cookie: a=1; Path=/\r\n" +
                       "Set-Cookie: b=2; Path=/\r\n" +
                       "Content-Type: text/plain\r\n" +
                       "Content-Length: " + to_str(len(body)) + "\r\n\r\n" +
                       body;
            if !send_all_fd(fd, to_bytes(resp), dl) {
                net.close(fd);
                return;
            }
            continue;
        }
        if req.path == "/api/stream-gated" {
            let head = "HTTP/1.1 200 OK\r\nContent-Type: text/plain\r\nTransfer-Encoding: chunked\r\n\r\n";
            if !send_all_fd(fd, to_bytes(head), dl) {
                net.close(fd);
                return;
            }
            if !send_all_fd(fd, to_bytes("a\r\nchunk-one|\r\n"), dl) {
                net.close(fd);
                return;
            }
            let _g = chan_recv(st.gate);
            if !send_all_fd(fd, to_bytes("9\r\nchunk-two\r\n0\r\n\r\n"), dl) {
                net.close(fd);
                return;
            }
            continue;
        }
        if req.path == "/api/stream-large" {
            let head = "HTTP/1.1 200 OK\r\nContent-Type: application/octet-stream\r\nTransfer-Encoding: chunked\r\n\r\n";
            if !send_all_fd(fd, to_bytes(head), dl) {
                net.close(fd);
                return;
            }
            let block = strings.bytes_zero(8192);
            let k = 0;
            while k < len(block) {
                block[k] = 48 + (k % 10);
                k = k + 1;
            }
            let i = 0;
            while i < 16 {
                let frame = to_bytes("2000\r\n") + block + b"\r\n";
                if !send_all_fd(fd, frame, dl) {
                    net.close(fd);
                    return;
                }
                i = i + 1;
            }
            if !send_all_fd(fd, b"0\r\n\r\n", dl) {
                net.close(fd);
                return;
            }
            continue;
        }
        if req.path == "/api/post-echo" {
            let body = "up-echo:" + to_str(req.body);
            let resp = "HTTP/1.1 200 OK\r\nContent-Length: " + to_str(len(body)) +
                       "\r\n\r\n" + body;
            if !send_all_fd(fd, to_bytes(resp), dl) {
                net.close(fd);
                return;
            }
            continue;
        }
        if req.path == "/api/redir" {
            let resp = "HTTP/1.1 302 Found\r\nLocation: /next\r\nContent-Length: 4\r\n\r\nmove";
            if !send_all_fd(fd, to_bytes(resp), dl) {
                net.close(fd);
                return;
            }
            continue;
        }
        let _r = send_all_fd(fd, to_bytes("HTTP/1.1 404 Not Found\r\nContent-Length: 3\r\n\r\n404"), dl);
    }
}

fn h1_upstream_accept(lfd: i32, st: UpState, done: chan[bool]) {
    while true {
        let ar = net.accept(lfd);
        guard let fd = ar else {
            chan_send(done, true);
            return;
        }
        bump_up(st);
        spawn handle_h1_upstream_conn(fd, st);
    }
}

fn handle_h2_upstream(st: UpState, req: http.Request, w: http2.ResponseWriter) {
    if req.path == "/h2up" {
        let proto = w.proto();
        let xfp = http.header_or(req, "x-forwarded-proto", "");
        let xff = http.header_or(req, "x-forwarded-for", "");
        let _r = w.respond(http.ok_text(proto + "|" + xfp + "|" + xff));
        return;
    }
    if req.path == "/h2stream" {
        w.set_header("content-type", "text/plain");
        let _h = w.write_header(200);
        let _w1 = w.write(to_bytes("h2u-1|"));
        let _g = chan_recv(st.gate);
        let _w2 = w.write(to_bytes("h2u-2"));
        let _f = w.finish();
        return;
    }
    let _r = w.respond(http.not_found());
}

fn run_tls_proxy(lfd: i32, sctx: rawptr, cfg: http2.ServerConfig,
                 proxy: httpc.ReverseProxy, done: chan[bool]) {
    let sr = http2.serve_tls(lfd, sctx, cfg, proxy, httpc.proxy_serve);
    guard let _ok = sr else let e = err_of(sr) {
        die("proxy serve_tls: " + e);
    }
    chan_send(done, true);
}

fn run_tls_h2_up(lfd: i32, sctx: rawptr, cfg: http2.ServerConfig,
                 st: UpState, done: chan[bool]) {
    let sr = http2.serve_tls(lfd, sctx, cfg, st, handle_h2_upstream);
    guard let _ok = sr else let e = err_of(sr) {
        die("h2 up serve_tls: " + e);
    }
    chan_send(done, true);
}

fn find_blank_line(b: bytes) -> int {
    let i = 0;
    while i + 3 < len(b) {
        if b[i] == 13 && b[i + 1] == 10 && b[i + 2] == 13 && b[i + 3] == 10 {
            return i;
        }
        i = i + 1;
    }
    return -1;
}

fn raw_tls_hop_check(front_port: int) {
    let cr = net.tls_client_ctx("tests/tls/cert.pem");
    guard let cctx = cr else let e = err_of(cr) { die("raw client ctx: " + e); }
    let ar = net.tls_ctx_alpn(cctx, "http/1.1");
    guard let _a = ar else let e = err_of(ar) { die("raw alpn: " + e); }
    let dr = net.tls_dial("localhost", front_port, cctx);
    guard let ssl = dr else let e = err_of(dr) { die("raw dial: " + e); }

    let raw_req = "GET /hello?x=1 HTTP/1.1\r\n" +
                  "Host: edge.example:8443\r\n" +
                  "Connection: keep-alive, x-custom-hop\r\n" +
                  "Keep-Alive: timeout=5\r\n" +
                  "Proxy-Authorization: secret\r\n" +
                  "Proxy-Connection: keep-alive\r\n" +
                  "TE: foo\r\n" +
                  "Upgrade: h2c\r\n" +
                  "X-Custom-Hop: dropme\r\n" +
                  "X-Forwarded-For: 10.0.0.9\r\n" +
                  "X-Keep-Me: yes\r\n\r\n";
    let dl = until_of(time.mono() + 10000000000);
    let sr = net.tls_send_until(ssl, to_bytes(raw_req), dl);
    guard let _s = sr else let e = err_of(sr) { die("raw send: " + e); }

    let want_body = "/api/hello?x=1|https|10.0.0.9, 127.0.0.1|edge.example:8443|yes";
    let buf = b"";
    let sep = -1;
    while sep < 0 {
        let rr = net.tls_recv_until(ssl, 16384, dl);
        guard let chunk = rr else let e = err_of(rr) { die("raw recv: " + e); }
        if len(chunk) == 0 { die("raw eof before head"); }
        buf = buf + chunk;
        sep = find_blank_line(buf);
    }
    let need = sep + 4 + len(want_body);
    while len(buf) < need {
        let rr = net.tls_recv_until(ssl, 16384, dl);
        guard let chunk = rr else let e = err_of(rr) { die("raw recv body: " + e); }
        if len(chunk) == 0 { die("raw eof in body"); }
        buf = buf + chunk;
    }
    net.tls_close(ssl);

    let head = strings.to_lower(to_str(buf[0..sep]));
    let body = to_str(buf[sep + 4..need]);
    expect(body, want_body, "raw hop forwarded body");

    if strings.contains(head, "x-resp-hop") ||
       strings.contains(head, "keep-alive:") ||
       strings.contains(head, "upgrade:") ||
       strings.contains(head, "proxy-authenticate:") {
        die("upstream hop-by-hop header leaked to client: " + head);
    }
    if !strings.contains(head, "x-upstream-keep: ok") {
        die("expected x-upstream-keep header: " + head);
    }
    if !strings.contains(head, "set-cookie: a=1; path=/") ||
       !strings.contains(head, "set-cookie: b=2; path=/") {
        // Check case-preserving value after header name lowercasing
        let raw_head_exact = to_str(buf[0..sep]);
        if !strings.contains(raw_head_exact, "a=1; Path=/") ||
           !strings.contains(raw_head_exact, "b=2; Path=/") {
            die("set-cookie values lost through proxy: " + raw_head_exact);
        }
    }
}

fn main() {
    let scr = net.tls_server_ctx("tests/tls/cert.pem", "tests/tls/key.pem");
    guard let sctx = scr else let e = err_of(scr) { die("server ctx: " + e); }

    // Upstream A: plain HTTP/1.1 keep-alive server
    let up_lr = net.listen(0);
    guard let up_lfd = up_lr else { die("up listen"); }
    let up_pr = net.port(up_lfd);
    guard let up_port = up_pr else { die("up port"); }
    let up_st = UpState { gate: make_chan(1), lock: make_mutex(), accepts: 0 };
    let up_done: chan[bool] = make_chan(1);
    spawn h1_upstream_accept(up_lfd, up_st, up_done);

    // Front A: unified TLS server + ReverseProxy -> Upstream A (/api)
    let pr1 = httpc.new_reverse_proxy("http://127.0.0.1:" + to_str(up_port) + "/api");
    guard let proxy1 = pr1 else let e = err_of(pr1) { die("new proxy1: " + e); }
    let front_lr = net.listen(0);
    guard let front_lfd = front_lr else { die("front listen"); }
    let front_pr = net.port(front_lfd);
    guard let front_port = front_pr else { die("front port"); }
    let front_done: chan[bool] = make_chan(1);
    let cfg = http2.default_server_config();
    spawn run_tls_proxy(front_lfd, sctx, cfg, proxy1, front_done);

    // 1. Hop-by-hop + Connection header stripping & X-Forwarded-* over raw TLS
    raw_tls_hop_check(front_port);
    expect_int(up_st.accepts, 1, "upstream 1st accept");
    expect_int(proxy1.client.dials, 1, "proxy1 dials 1");
    expect_int(proxy1.client.idle_count(), 1, "proxy1 upstream idle pooled");
    println("proxy hop-by-hop and forwarded headers ok");

    // 2. HTTP/2 front client -> ReverseProxy -> pooled HTTP/1.1 upstream
    let dl = until_of(time.mono() + 10000000000);
    let base = "https://localhost:" + to_str(front_port);
    let c2 = httpc.new_client();
    c2.disable_proxy();
    c2.enable_http2();

    let req_h2 = httpc.new_request("GET", base + "/hello?x=2");
    req_h2.ca_path = "tests/tls/cert.pem";
    req_h2.headers["x-keep-me"] = "yes";
    let g_h2 = c2.send(req_h2, dl);
    guard let r_h2 = g_h2 else let e = err_of(g_h2) { die("h2 proxy get: " + e); }
    expect(r_h2.proto, "HTTP/2", "front h2 proto");
    expect(to_str(r_h2.body),
           "/api/hello?x=2|https|127.0.0.1|localhost:" + to_str(front_port) + "|yes",
           "h2 forwarded body");
    expect_int(len(r_h2.set_cookies), 2, "set-cookie count over h2 proxy");

    // POST body round-trip & 302 passthrough on same pooled upstream conn
    let rp = httpc.new_request("POST", base + "/post-echo");
    rp.ca_path = "tests/tls/cert.pem";
    rp.body = to_bytes("proxy-body");
    let gp = c2.send(rp, dl);
    guard let respp = gp else let e = err_of(gp) { die("h2 proxy post: " + e); }
    expect(to_str(respp.body), "up-echo:proxy-body", "post echo body");

    let rr_req = httpc.new_request("GET", base + "/redir");
    rr_req.ca_path = "tests/tls/cert.pem";
    rr_req.max_redirects = 0;
    let gr = c2.send(rr_req, dl);
    guard let respr = gr else let e = err_of(gr) { die("h2 proxy redir: " + e); }
    expect_int(respr.status, 302, "302 passthrough");
    expect(respr.header("location") ?? "", "/next", "302 location");

    expect_int(up_st.accepts, 1, "upstream H1 connection reused");
    expect_int(proxy1.client.dials, 1, "proxy1 still 1 dial");
    expect_int(proxy1.client.idle_count(), 1, "proxy1 idle still 1");
    println("proxy h1 upstream pooling ok");

    // 3. True incremental streaming + >64KB flow-control backpressure
    let c1 = httpc.new_client();
    c1.disable_proxy();
    c1.disable_http2();

    // Streaming over front HTTP/1.1
    let rs1 = httpc.new_request("GET", base + "/stream-gated");
    rs1.ca_path = "tests/tls/cert.pem";
    let os1 = c1.open(rs1, dl);
    guard let sr1 = os1 else let e = err_of(os1) { die("proxy h1 stream open: " + e); }
    let ch1 = sr1.read(dl);
    guard let oc1 = ch1 else let e = err_of(ch1) { die("proxy h1 stream read1: " + e); }
    guard let b1 = oc1 else { die("expected proxy h1 chunk1"); }
    expect(to_str(b1), "chunk-one|", "proxy h1 gated chunk1");
    chan_send(up_st.gate, true);
    let rest1 = sr1.read_all(4096, dl);
    guard let rb1 = rest1 else let e = err_of(rest1) { die("proxy h1 rest: " + e); }
    expect(to_str(rb1), "chunk-two", "proxy h1 gated chunk2");

    // Streaming over front HTTP/2
    let rs2 = httpc.new_request("GET", base + "/stream-gated");
    rs2.ca_path = "tests/tls/cert.pem";
    let os2 = c2.open(rs2, dl);
    guard let sr2 = os2 else let e = err_of(os2) { die("proxy h2 stream open: " + e); }
    let ch2 = sr2.read(dl);
    guard let oc2 = ch2 else let e = err_of(ch2) { die("proxy h2 stream read1: " + e); }
    guard let b2 = oc2 else { die("expected proxy h2 chunk1"); }
    expect(to_str(b2), "chunk-one|", "proxy h2 gated chunk1");
    chan_send(up_st.gate, true);
    let rest2 = sr2.read_all(4096, dl);
    guard let rb2 = rest2 else let e = err_of(rest2) { die("proxy h2 rest: " + e); }
    expect(to_str(rb2), "chunk-two", "proxy h2 gated chunk2");

    // 128 KB streaming over front H2 through proxy
    let rl = httpc.new_request("GET", base + "/stream-large");
    rl.ca_path = "tests/tls/cert.pem";
    let gl = c2.send(rl, dl);
    guard let respl = gl else let e = err_of(gl) { die("proxy stream-large: " + e); }
    expect_int(len(respl.body), 131072, "proxy large stream len");
    if respl.body[0] != 48 || respl.body[131071] != (48 + (8191 % 10)) {
        die("proxy large stream corruption");
    }

    // Mid-stream client cancel over H2 cleanly aborts upstream without wedging H2 conn
    let r_early = httpc.new_request("GET", base + "/stream-gated");
    r_early.ca_path = "tests/tls/cert.pem";
    let o_early = c2.open(r_early, dl);
    guard let sr_early = o_early else let e = err_of(o_early) { die("early open: " + e); }
    let ce = sr_early.read(dl);
    guard let oce = ce else let e = err_of(ce) { die("early read: " + e); }
    guard let be = oce else { die("expected early chunk"); }
    expect(to_str(be), "chunk-one|", "early chunk1");
    sr_early.close();
    chan_send(up_st.gate, true);
    let r_after = httpc.new_request("GET", base + "/hello?x=after");
    r_after.ca_path = "tests/tls/cert.pem";
    let g_after = c2.send(r_after, dl);
    guard let resp_after = g_after else let e = err_of(g_after) { die("after cancel: " + e); }
    expect_int(resp_after.status, 200, "h2 conn healthy after cancel");
    println("proxy streaming and backpressure ok");

    // 4. Upstream TLS HTTP/2 pooling through ReverseProxy
    let up2_scr = net.tls_server_ctx("tests/tls/cert.pem", "tests/tls/key.pem");
    guard let up2_sctx = up2_scr else let e = err_of(up2_scr) { die("up2 ctx: " + e); }
    let up2_lr = net.listen(0);
    guard let up2_lfd = up2_lr else { die("up2 listen"); }
    let up2_pr = net.port(up2_lfd);
    guard let up2_port = up2_pr else { die("up2 port"); }
    let up2_st = UpState { gate: make_chan(1), lock: make_mutex(), accepts: 0 };
    let up2_done: chan[bool] = make_chan(1);
    spawn run_tls_h2_up(up2_lfd, up2_sctx, cfg, up2_st, up2_done);

    let pr2 = httpc.new_reverse_proxy("https://localhost:" + to_str(up2_port));
    guard let proxy2 = pr2 else let e = err_of(pr2) { die("new proxy2: " + e); }
    proxy2.ca_path = "tests/tls/cert.pem";
    let front2_lr = net.listen(0);
    guard let front2_lfd = front2_lr else { die("front2 listen"); }
    let front2_pr = net.port(front2_lfd);
    guard let front2_port = front2_pr else { die("front2 port"); }
    let front2_done: chan[bool] = make_chan(1);
    spawn run_tls_proxy(front2_lfd, sctx, cfg, proxy2, front2_done);

    let base2 = "https://localhost:" + to_str(front2_port);
    let u2a = httpc.new_request("GET", base2 + "/h2up");
    u2a.ca_path = "tests/tls/cert.pem";
    let g2a = c2.send(u2a, dl);
    guard let r2a = g2a else let e = err_of(g2a) { die("h2 upstream a: " + e); }
    expect(to_str(r2a.body), "HTTP/2.0|https|127.0.0.1", "h2 upstream body");

    let u2s = httpc.new_request("GET", base2 + "/h2stream");
    u2s.ca_path = "tests/tls/cert.pem";
    let o2s = c2.open(u2s, dl);
    guard let sr2s = o2s else let e = err_of(o2s) { die("h2 up stream open: " + e); }
    let c2s1 = sr2s.read(dl);
    guard let oc2s1 = c2s1 else let e = err_of(c2s1) { die("h2 up stream read1: " + e); }
    guard let b2s1 = oc2s1 else { die("expected h2u-1|"); }
    expect(to_str(b2s1), "h2u-1|", "h2 up gated chunk1");
    chan_send(up2_st.gate, true);
    let r2s2 = sr2s.read_all(4096, dl);
    guard let b2s2 = r2s2 else let e = err_of(r2s2) { die("h2 up stream rest: " + e); }
    expect(to_str(b2s2), "h2u-2", "h2 up gated chunk2");
    expect_int(proxy2.client.h2_count(), 1, "proxy2 h2 pooled");
    expect_int(proxy2.client.dials, 1, "proxy2 single h2 dial");
    println("proxy h2 upstream pooling ok");

    // 5. Unreachable upstream returns 502 Bad Gateway cleanly
    let dead_lr = net.listen(0);
    guard let dead_lfd = dead_lr else { die("dead listen"); }
    let dead_pr = net.port(dead_lfd);
    guard let dead_port = dead_pr else { die("dead port"); }
    net.close(dead_lfd);

    let pr3 = httpc.new_reverse_proxy("http://127.0.0.1:" + to_str(dead_port));
    guard let proxy3 = pr3 else let e = err_of(pr3) { die("new proxy3: " + e); }
    let f3_lr = net.listen(0);
    guard let f3_lfd = f3_lr else { die("f3 listen"); }
    let f3_pr = net.port(f3_lfd);
    guard let f3_port = f3_pr else { die("f3 port"); }
    let f3_done: chan[bool] = make_chan(1);
    spawn run_tls_proxy(f3_lfd, sctx, cfg, proxy3, f3_done);

    let r502 = httpc.new_request("GET", "https://localhost:" + to_str(f3_port) + "/x");
    r502.ca_path = "tests/tls/cert.pem";
    let g502 = c2.send(r502, dl);
    guard let resp502 = g502 else let e = err_of(g502) { die("502 call: " + e); }
    expect_int(resp502.status, 502, "bad gateway status");
    expect(to_str(resp502.body), "bad gateway", "bad gateway body");
    println("proxy 502 ok");

    c1.close_idle();
    c2.close_idle();
    proxy1.client.close_idle();
    proxy2.client.close_idle();
    proxy3.client.close_idle();
    net.close(front_lfd);
    net.close(up_lfd);
    net.close(front2_lfd);
    net.close(up2_lfd);
    net.close(f3_lfd);
    let _d1 = chan_recv(front_done);
    let _d2 = chan_recv(up_done);
    let _d3 = chan_recv(front2_done);
    let _d4 = chan_recv(up2_done);
    let _d5 = chan_recv(f3_done);
    println("reverse proxy shutdown ok");
}

main();
