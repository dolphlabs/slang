// Unified TLS server (HTTP/1.1 + HTTP/2 over ALPN) via http2.serve_tls.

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

gc struct ServerState {
    gate: chan[bool],
    lock: mutex,
    h1_hits: int,
    h2_hits: int,
}

fn bump(st: ServerState, proto: str) {
    mutex_lock(st.lock);
    if proto == "HTTP/2.0" {
        st.h2_hits = st.h2_hits + 1;
    } else {
        st.h1_hits = st.h1_hits + 1;
    }
    mutex_unlock(st.lock);
}

fn handle(st: ServerState, req: http.Request, w: http2.ResponseWriter) {
    let proto = w.proto();
    bump(st, proto);

    if req.path == "/info" {
        let host = http.header_or(req, "host", "");
        let msg = proto + "|" + w.peer_addr() + "|" + host;
        let _r = w.respond(http.ok_text(msg));
        return;
    }
    if req.path == "/empty" {
        let _h = w.write_header(204);
        let _f = w.finish();
        return;
    }
    if req.path == "/echo" {
        let _r = w.respond(http.ok_text("echo:" + to_str(req.body)));
        return;
    }
    if req.path == "/headers-test" {
        w.set_header("x-hdr", "old");
        w.set_header("x-hdr", "new");
        w.add_header("x-multi", "one");
        w.add_header("x-multi", "two");
        w.set_header("content-type", "text/plain");
        let _h = w.write_header(200);
        let _w = w.write(to_bytes("hdr-ok"));
        let _f = w.finish();
        return;
    }
    if req.path == "/stream-gated" {
        w.set_header("content-type", "text/plain; charset=utf-8");
        let _h = w.write_header(200);
        let _w1 = w.write(to_bytes(proto + ":part1|"));
        let _g = chan_recv(st.gate);
        let _w2 = w.write(to_bytes("part2"));
        let _f = w.finish();
        return;
    }
    if req.path == "/stream-large" {
        w.set_header("content-type", "application/octet-stream");
        let _h = w.write_header(200);
        let block = strings.bytes_zero(8192);
        let k = 0;
        while k < len(block) {
            block[k] = 65 + (k % 26);
            k = k + 1;
        }
        let i = 0;
        while i < 16 {
            let wr = w.write(block);
            guard let _n = wr else let e = err_of(wr) {
                die("stream-large write: " + e);
            }
            i = i + 1;
        }
        let _f = w.finish();
        return;
    }
    let _r = w.respond(http.not_found());
}

fn stateless_handle(req: http.Request, w: http2.ResponseWriter) {
    let _r = w.respond(http.ok_text("fn:" + w.proto() + ":" + req.path));
}

fn serve_fn_loop(lfd: i32, sctx: rawptr, cfg: http2.ServerConfig,
                 done: chan[bool]) {
    let sr = http2.serve_tls_fn(lfd, sctx, cfg, stateless_handle);
    guard let _ok = sr else let e = err_of(sr) {
        die("serve_tls_fn: " + e);
    }
    chan_send(done, true);
}

fn raw_h1_chunked_post(port: int) {
    let cr = net.tls_client_ctx("tests/tls/cert.pem");
    guard let cctx = cr else { die("chunked post ctx"); }
    let ar = net.tls_ctx_alpn(cctx, "http/1.1");
    guard let _a = ar else { die("chunked post alpn"); }
    let dr = net.tls_dial("localhost", port, cctx);
    guard let ssl = dr else { die("chunked post dial"); }
    let req = "POST /echo HTTP/1.1\r\n" +
              "Host: localhost\r\n" +
              "Transfer-Encoding: chunked\r\n" +
              "Connection: close\r\n\r\n" +
              "7\r\nchunked\r\n9\r\n-req-body\r\n0\r\n\r\n";
    let dl = until_of(time.mono() + 10000000000);
    let _sr = net.tls_send_until(ssl, to_bytes(req), dl);
    let got = b"";
    while true {
        let rr = net.tls_recv_until(ssl, 4096, dl);
        guard let chunk = rr else { break; }
        if len(chunk) == 0 { break; }
        got = got + chunk;
    }
    net.tls_close(ssl);
    if !strings.contains(to_str(got), "echo:chunked-req-body") {
        die("h1 chunked request failed: " + to_str(got));
    }
}

fn serve_loop(lfd: i32, sctx: rawptr, cfg: http2.ServerConfig, st: ServerState,
              done: chan[bool]) {
    let sr = http2.serve_tls(lfd, sctx, cfg, st, handle);
    guard let _ok = sr else let e = err_of(sr) {
        die("serve_tls: " + e);
    }
    chan_send(done, true);
}

fn h2_worker(c: httpc.Client, url: str, dl: until, out: chan[str]) {
    let req = httpc.new_request("GET", url);
    req.ca_path = "tests/tls/cert.pem";
    let rr = c.send(req, dl);
    guard let resp = rr else let e = err_of(rr) {
        chan_send(out, "ERR:" + e);
        return;
    }
    chan_send(out, resp.proto + "|" + to_str(resp.body));
}

fn main() {
    let scr = net.tls_server_ctx("tests/tls/cert.pem", "tests/tls/key.pem");
    guard let sctx = scr else let e = err_of(scr) { die("server ctx: " + e); }

    let lr = net.listen(0);
    guard let lfd = lr else let e = err_of(lr) { die("listen: " + e); }
    let pr = net.port(lfd);
    guard let port = pr else let e = err_of(pr) { die("port: " + e); }

    let st = ServerState {
        gate: make_chan(1),
        lock: make_mutex(),
        h1_hits: 0,
        h2_hits: 0
    };
    let srv_done: chan[bool] = make_chan(1);
    let cfg = http2.default_server_config();
    spawn serve_loop(lfd, sctx, cfg, st, srv_done);

    let dl = until_of(time.mono() + 10000000000);
    let base = "https://localhost:" + to_str(port);

    // 1. HTTP/1.1 client over unified TLS port (keep-alive pooled)
    let c1 = httpc.new_client();
    c1.disable_proxy();
    c1.disable_http2();

    let r1 = httpc.new_request("GET", base + "/info");
    r1.ca_path = "tests/tls/cert.pem";
    let g1 = c1.send(r1, dl);
    guard let resp1 = g1 else let e = err_of(g1) { die("h1 info: " + e); }
    expect(resp1.proto, "HTTP/1.1", "h1 proto");
    expect(to_str(resp1.body), "HTTP/1.1|127.0.0.1|localhost:" + to_str(port),
           "h1 info body");
    expect_int(c1.idle_count(), 1, "h1 pooled idle count");

    // Reuse same HTTP/1.1 keep-alive connection for HEAD, 204, POST
    let rh1 = httpc.new_request("HEAD", base + "/info");
    rh1.ca_path = "tests/tls/cert.pem";
    let gh1 = c1.send(rh1, dl);
    guard let resph1 = gh1 else let e = err_of(gh1) { die("h1 head: " + e); }
    expect_int(resph1.status, 200, "h1 head status");
    expect_int(len(resph1.body), 0, "h1 head empty body");

    let re1 = httpc.new_request("GET", base + "/empty");
    re1.ca_path = "tests/tls/cert.pem";
    let ge1 = c1.send(re1, dl);
    guard let respe1 = ge1 else let e = err_of(ge1) { die("h1 empty: " + e); }
    expect_int(respe1.status, 204, "h1 204 status");

    let rp1 = httpc.new_request("POST", base + "/echo");
    rp1.ca_path = "tests/tls/cert.pem";
    rp1.body = to_bytes("payload-h1");
    let gp1 = c1.send(rp1, dl);
    guard let respp1 = gp1 else let e = err_of(gp1) { die("h1 post: " + e); }
    expect(to_str(respp1.body), "echo:payload-h1", "h1 echo body");
    expect_int(c1.dials, 1, "h1 single dial reused");

    // Incremental gated chunked stream over HTTP/1.1 TLS
    let rs1 = httpc.new_request("GET", base + "/stream-gated");
    rs1.ca_path = "tests/tls/cert.pem";
    let os1 = c1.open(rs1, dl);
    guard let sr1 = os1 else let e = err_of(os1) { die("h1 stream open: " + e); }
    let ch1 = sr1.read(dl);
    guard let oc1 = ch1 else let e = err_of(ch1) { die("h1 stream read1: " + e); }
    guard let b1 = oc1 else { die("expected h1 chunk1"); }
    expect(to_str(b1), "HTTP/1.1:part1|", "h1 gated chunk1");
    chan_send(st.gate, true);
    let rest1 = sr1.read_all(4096, dl);
    guard let rb1 = rest1 else let e = err_of(rest1) { die("h1 stream rest: " + e); }
    expect(to_str(rb1), "part2", "h1 gated chunk2");
    println("unified tls http/1.1 ok");

    // 2. HTTP/2 client on the EXACT same TLS port via ALPN
    let c2 = httpc.new_client();
    c2.disable_proxy();
    c2.enable_http2();

    let r2 = httpc.new_request("GET", base + "/info");
    r2.ca_path = "tests/tls/cert.pem";
    let g2 = c2.send(r2, dl);
    guard let resp2 = g2 else let e = err_of(g2) { die("h2 info: " + e); }
    expect(resp2.proto, "HTTP/2", "h2 proto");
    expect(to_str(resp2.body), "HTTP/2.0|127.0.0.1|localhost:" + to_str(port),
           "h2 info body");
    expect_int(c2.h2_count(), 1, "h2 pool count");

    // HEAD, 204, POST over HTTP/2
    let rh2 = httpc.new_request("HEAD", base + "/info");
    rh2.ca_path = "tests/tls/cert.pem";
    let gh2 = c2.send(rh2, dl);
    guard let resph2 = gh2 else let e = err_of(gh2) { die("h2 head: " + e); }
    expect_int(resph2.status, 200, "h2 head status");
    expect_int(len(resph2.body), 0, "h2 head body empty");

    let re2 = httpc.new_request("GET", base + "/empty");
    re2.ca_path = "tests/tls/cert.pem";
    let ge2 = c2.send(re2, dl);
    guard let respe2 = ge2 else let e = err_of(ge2) { die("h2 empty: " + e); }
    expect_int(respe2.status, 204, "h2 204 status");

    let rp2 = httpc.new_request("POST", base + "/echo");
    rp2.ca_path = "tests/tls/cert.pem";
    rp2.body = to_bytes("payload-h2");
    let gp2 = c2.send(rp2, dl);
    guard let respp2 = gp2 else let e = err_of(gp2) { die("h2 post: " + e); }
    expect(to_str(respp2.body), "echo:payload-h2", "h2 echo body");

    // 6 concurrent multiplexed HTTP/2 requests on one connection
    let mch: chan[str] = make_chan(6);
    let i = 0;
    while i < 6 {
        spawn h2_worker(c2, base + "/info", dl, mch);
        i = i + 1;
    }
    let j = 0;
    while j < 6 {
        let mv = chan_recv(mch) ?? "closed";
        if !strings.has_prefix(mv, "HTTP/2|HTTP/2.0|127.0.0.1|") {
            die("h2 multiplex bad: " + mv);
        }
        j = j + 1;
    }
    expect_int(c2.dials, 1, "h2 single connection reused");

    // Gated incremental streaming over HTTP/2
    let rs2 = httpc.new_request("GET", base + "/stream-gated");
    rs2.ca_path = "tests/tls/cert.pem";
    let os2 = c2.open(rs2, dl);
    guard let sr2 = os2 else let e = err_of(os2) { die("h2 stream open: " + e); }
    let ch2 = sr2.read(dl);
    guard let oc2 = ch2 else let e = err_of(ch2) { die("h2 stream read1: " + e); }
    guard let b2 = oc2 else { die("expected h2 chunk1"); }
    expect(to_str(b2), "HTTP/2.0:part1|", "h2 gated chunk1");
    chan_send(st.gate, true);
    let rest2 = sr2.read_all(4096, dl);
    guard let rb2 = rest2 else let e = err_of(rest2) { die("h2 stream rest: " + e); }
    expect(to_str(rb2), "part2", "h2 gated chunk2");

    // >64 KB streaming body over HTTP/2 (exercises flow-control WINDOW_UPDATE + ack backpressure)
    let rl2 = httpc.new_request("GET", base + "/stream-large");
    rl2.ca_path = "tests/tls/cert.pem";
    let gl2 = c2.send(rl2, dl);
    guard let respl2 = gl2 else let e = err_of(gl2) { die("h2 stream large: " + e); }
    expect_int(len(respl2.body), 131072, "h2 large body len");
    if respl2.body[0] != 65 || respl2.body[131071] != (65 + (8191 % 26)) {
        die("h2 large body corruption");
    }
    println("unified tls http/2 ok");

    c1.close_idle();
    c2.close_idle();

    // 3. Raw HTTP/1.1 chunked POST body + set_header/add_header semantics
    raw_h1_chunked_post(port);
    let rhdr = httpc.new_request("GET", base + "/headers-test");
    rhdr.ca_path = "tests/tls/cert.pem";
    let ghdr = c2.send(rhdr, dl);
    guard let resph = ghdr else let e = err_of(ghdr) { die("headers-test: " + e); }
    expect(resph.header("x-hdr") ?? "", "new", "set_header override");
    if !strings.contains(resph.header("x-multi") ?? "", "one") ||
       !strings.contains(resph.header("x-multi") ?? "", "two") {
        die("add_header values missing: " + (resph.header("x-multi") ?? ""));
    }

    // 4. Stateless serve_tls_fn handles both HTTP/1.1 and HTTP/2
    let lr2 = net.listen(0);
    guard let lfd2 = lr2 else { die("listen2"); }
    let pr2 = net.port(lfd2);
    guard let port2 = pr2 else { die("port2"); }
    let scr2 = net.tls_server_ctx("tests/tls/cert.pem", "tests/tls/key.pem");
    guard let sctx2 = scr2 else { die("server ctx2"); }
    let fn_done: chan[bool] = make_chan(1);
    spawn serve_fn_loop(lfd2, sctx2, cfg, fn_done);
    let base2 = "https://localhost:" + to_str(port2);

    let rf1 = httpc.new_request("GET", base2 + "/a");
    rf1.ca_path = "tests/tls/cert.pem";
    let gf1 = c1.send(rf1, dl);
    guard let respf1 = gf1 else let e = err_of(gf1) { die("fn h1: " + e); }
    expect(to_str(respf1.body), "fn:HTTP/1.1:/a", "serve_tls_fn h1");

    let rf2 = httpc.new_request("GET", base2 + "/b");
    rf2.ca_path = "tests/tls/cert.pem";
    let gf2 = c2.send(rf2, dl);
    guard let respf2 = gf2 else let e = err_of(gf2) { die("fn h2: " + e); }
    expect(to_str(respf2.body), "fn:HTTP/2.0:/b", "serve_tls_fn h2");

    c1.close_idle();
    c2.close_idle();
    net.close(lfd2);
    let _fnd = chan_recv(fn_done);

    net.close(lfd);
    let _sd = chan_recv(srv_done);
    if st.h1_hits < 5 || st.h2_hits < 12 {
        die("unexpected hit counts");
    }
    println("unified tls shutdown ok");
}

main();
