// httpc automatic ALPN HTTP/2 negotiation, multiplexing, streaming, and HTTP/1.1 fallback.

import "net";
import "http2";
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

gc struct Stats {
    accepts: int,
    h1_accepts: int,
    lock: mutex,
}

fn bump_h2(st: Stats) {
    mutex_lock(st.lock);
    st.accepts = st.accepts + 1;
    mutex_unlock(st.lock);
}

fn bump_h1(st: Stats) {
    mutex_lock(st.lock);
    st.h1_accepts = st.h1_accepts + 1;
    mutex_unlock(st.lock);
}

fn handle_h2_req(req: http2.Req, wch: chan[http2.WMsg], gate: chan[bool],
                 g: chan[bool]) {
    let extra: [http2.Header] = [
        http2.Header { name: "content-type", value: "text/plain" }
    ];
    if req.path == "/stream-gated" {
        let hs: [http2.Header] = [
            http2.Header { name: ":status", value: "200" },
            http2.Header { name: "content-type", value: "text/plain" }
        ];
        let blk = http2.encode_block(hs);
        let head = http2.header_bytes(http2.T_HEADERS, http2.FLAG_END_HEADERS,
                                      req.stream, len(blk)) + blk;
        chan_send(wch, http2.stream_open_msg(req.stream, head));
        chan_send(wch, http2.stream_data_msg(req.stream, to_bytes("h2-part1|"), false));
        chan_recv(gate);
        chan_send(wch, http2.stream_data_msg(req.stream, to_bytes("h2-part2"), true));
        http2.gate_leave(g);
        return;
    }
    if req.path == "/echo-upload" {
        chan_send(wch, http2.response_msg(req.stream, "200", extra,
                                          to_bytes("up:" + to_str(req.body))));
        http2.gate_leave(g);
        return;
    }
    if req.path == "/early-h2" {
        let hs: [http2.Header] = [
            http2.Header { name: ":status", value: "200" }
        ];
        let blk = http2.encode_block(hs);
        let head = http2.header_bytes(http2.T_HEADERS, http2.FLAG_END_HEADERS,
                                      req.stream, len(blk)) + blk;
        chan_send(wch, http2.stream_open_msg(req.stream, head));
        chan_send(wch, http2.stream_data_msg(req.stream, to_bytes("first-h2"), false));
        // Client closes this stream early with RST_STREAM; close outbound cleanly after pause.
        time.sleep(50000000);
        chan_send(wch, http2.stream_data_msg(req.stream, b"", true));
        http2.gate_leave(g);
        return;
    }
    chan_send(wch, http2.response_msg(req.stream, "200", extra,
                                      to_bytes("ok:" + req.path)));
    http2.gate_leave(g);
}

fn h2_server_writer(t: http2.Transport, wch: chan[http2.WMsg], write_ns: int,
                    done: chan[bool]) {
    http2.writer_task(t, wch, write_ns);
    chan_send(done, true);
}

fn serve_h2_conn(ssl: rawptr, gate: chan[bool]) {
    let proto = net.tls_alpn(ssl);
    if !http2.alpn_is_h2(proto) {
        net.tls_close(ssl);
        return;
    }
    let t = http2.transport_tls(ssl);
    let cn = http2.conn_new();
    let rd = http2.reader_new();
    let wch: chan[http2.WMsg] = make_chan(32);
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
        http2.gate_enter(g);
        spawn handle_h2_req(req, wch, gate, g);
    }
}

fn accept_h2_loop(lfd: i32, sctx: rawptr, st: Stats, gate: chan[bool],
                  stop: chan[bool]) {
    while true {
        let ar = net.tls_accept(lfd, sctx);
        guard let ssl = ar else {
            chan_send(stop, true);
            return;
        }
        bump_h2(st);
        spawn serve_h2_conn(ssl, gate);
    }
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

fn serve_h1_tls_conn(ssl: rawptr) {
    let dl = until_of(time.mono() + 5000000000);
    let buf = b"";
    while true {
        let sep = find_head_end(buf);
        while sep < 0 {
            let rr = net.tls_recv_until(ssl, 4096, dl);
            guard let g = rr else { net.tls_close(ssl); return; }
            if len(g) == 0 { net.tls_close(ssl); return; }
            buf = buf + g;
            sep = find_head_end(buf);
        }
        buf = buf[sep + 4..];
        let body = "h1-fallback";
        let resp = "HTTP/1.1 200 OK\r\nContent-Length: " + to_str(len(body)) + "\r\n\r\n" + body;
        let sr = net.tls_send_until(ssl, to_bytes(resp), dl);
        guard let _n = sr else { net.tls_close(ssl); return; }
    }
}

fn accept_h1_loop(lfd: i32, sctx: rawptr, st: Stats, stop: chan[bool]) {
    while true {
        let ar = net.tls_accept(lfd, sctx);
        guard let ssl = ar else {
            chan_send(stop, true);
            return;
        }
        bump_h1(st);
        spawn serve_h1_tls_conn(ssl);
    }
}

fn worker_call(c: httpc.Client, url: str, dl: until, out: chan[str]) {
    let req = httpc.new_request("GET", url);
    req.ca_path = "tests/tls/cert.pem";
    let r = c.send(req, dl);
    guard let resp = r else let e = err_of(r) {
        chan_send(out, "ERR:" + e);
        return;
    }
    chan_send(out, resp.proto + "|" + to_str(resp.body));
}

fn send_upload_chunks(ch: chan[bytes]) {
    chan_send(ch, to_bytes("h2-one-"));
    time.sleep(5000000);
    chan_send(ch, to_bytes("two"));
    chan_close(ch);
}

fn main() {
    let sc = net.tls_server_ctx("tests/tls/cert.pem", "tests/tls/key.pem");
    guard let sctx = sc else let e = err_of(sc) { die("server ctx: " + e); }
    let ar = net.tls_ctx_alpn(sctx, "h2,http/1.1");
    guard let _a = ar else let e = err_of(ar) { die("alpn h2: " + e); }

    let lr = net.listen(0);
    guard let lfd = lr else let e = err_of(lr) { die("listen: " + e); }
    let pr = net.port(lfd);
    guard let port = pr else let e = err_of(pr) { die("port: " + e); }

    let sc11 = net.tls_server_ctx("tests/tls/cert.pem", "tests/tls/key.pem");
    guard let sctx11 = sc11 else let e = err_of(sc11) { die("ctx11: " + e); }
    let ar11 = net.tls_ctx_alpn(sctx11, "http/1.1");
    guard let _a11 = ar11 else let e = err_of(ar11) { die("alpn 11: " + e); }

    let lr11 = net.listen(0);
    guard let lfd11 = lr11 else let e = err_of(lr11) { die("listen11: " + e); }
    let pr11 = net.port(lfd11);
    guard let port11 = pr11 else let e = err_of(pr11) { die("port11: " + e); }

    let st = Stats { accepts: 0, h1_accepts: 0, lock: make_mutex() };
    let gate: chan[bool] = make_chan(1);
    let stop1: chan[bool] = make_chan(1);
    let stop2: chan[bool] = make_chan(1);
    spawn accept_h2_loop(lfd, sctx, st, gate, stop1);
    spawn accept_h1_loop(lfd11, sctx11, st, stop2);

    let c = httpc.new_client();
    c.disable_proxy();
    let dl = until_of(time.mono() + 5000000000);
    let base = "https://localhost:" + to_str(port);

    // 1. Warm up ALPN HTTP/2 connection
    let req0 = httpc.new_request("GET", base + "/warm");
    req0.ca_path = "tests/tls/cert.pem";
    let r0 = c.send(req0, dl);
    guard let resp0 = r0 else let e = err_of(r0) { die("warm: " + e); }
    expect(resp0.proto, "HTTP/2", "warm proto");
    expect(to_str(resp0.body), "ok:/warm", "warm body");
    expect_int(st.accepts, 1, "warm accepts");
    expect_int(c.dials, 1, "warm dials");
    expect_int(c.h2_count(), 1, "h2 pool count");
    println("alpn h2 ok");

    // 2. 6 concurrent requests multiplex over the single pooled H2 connection
    let results: chan[str] = make_chan(6);
    let i = 0;
    while i < 6 {
        spawn worker_call(c, base + "/m/" + to_str(i), dl, results);
        i = i + 1;
    }
    let j = 0;
    while j < 6 {
        let msg = chan_recv(results) ?? "closed";
        if !strings.has_prefix(msg, "HTTP/2|ok:/m/") {
            die("multiplex call failed: " + msg);
        }
        j = j + 1;
    }
    expect_int(st.accepts, 1, "multiplex accepts");
    expect_int(c.dials, 1, "multiplex dials");
    if c.reuses < 6 {
        die("expected at least 6 H2 reuses, got " + to_str(c.reuses));
    }
    println("h2 multiplex ok");

    // 3. Gated incremental HTTP/2 streaming response
    let rs = httpc.new_request("GET", base + "/stream-gated");
    rs.ca_path = "tests/tls/cert.pem";
    let or = c.open(rs, dl);
    guard let sr = or else let e = err_of(or) { die("h2 open stream: " + e); }
    expect(sr.proto, "HTTP/2", "h2 stream proto");
    let ch1 = sr.read(dl);
    guard let oc1 = ch1 else let e = err_of(ch1) { die("h2 stream read1: " + e); }
    guard let b1 = oc1 else { die("expected h2-part1"); }
    expect(to_str(b1), "h2-part1|", "h2 part1");
    chan_send(gate, true);
    let rest = sr.read_all(4096, dl);
    guard let b2 = rest else let e = err_of(rest) { die("h2 stream read_all: " + e); }
    expect(to_str(b2), "h2-part2", "h2 part2");
    println("h2 stream read ok");

    // 4. Streaming request upload over HTTP/2
    let uch: chan[bytes] = make_chan(4);
    let ru = httpc.new_request("POST", base + "/echo-upload");
    ru.ca_path = "tests/tls/cert.pem";
    ru.set_body_stream(uch, -1);
    spawn send_upload_chunks(uch);
    let r_up = c.open(ru, dl);
    guard let sr_up = r_up else let e = err_of(r_up) { die("h2 upload open: " + e); }
    let up_body = sr_up.read_all(4096, dl);
    guard let ub = up_body else let e = err_of(up_body) { die("h2 upload body: " + e); }
    expect(to_str(ub), "up:h2-one-two", "h2 upload echo");
    println("h2 stream upload ok");

    // 5. Early close on one H2 stream resets cleanly without breaking connection
    let re = httpc.new_request("GET", base + "/early-h2");
    re.ca_path = "tests/tls/cert.pem";
    let oe = c.open(re, dl);
    guard let sre = oe else let e = err_of(oe) { die("h2 early open: " + e); }
    let ce = sre.read(dl);
    guard let oce = ce else let e = err_of(ce) { die("h2 early read: " + e); }
    guard let be = oce else { die("expected first-h2"); }
    expect(to_str(be), "first-h2", "early h2 chunk");
    sre.close();

    let ra = httpc.new_request("GET", base + "/after-reset");
    ra.ca_path = "tests/tls/cert.pem";
    let resp_a = c.send(ra, dl);
    guard let ok_a = resp_a else let e = err_of(resp_a) { die("after reset: " + e); }
    expect(to_str(ok_a.body), "ok:/after-reset", "after reset body");
    expect_int(st.accepts, 1, "still 1 H2 TLS connection");
    println("h2 early close ok");

    // 6. HTTP/1.1 TLS fallback when server offers only http/1.1
    let base11 = "https://localhost:" + to_str(port11);
    let rf1 = httpc.new_request("GET", base11 + "/a");
    rf1.ca_path = "tests/tls/cert.pem";
    let res_f1 = c.send(rf1, dl);
    guard let ok_f1 = res_f1 else let e = err_of(res_f1) { die("h1 tls 1: " + e); }
    expect(ok_f1.proto, "HTTP/1.1", "h1 fallback proto");
    expect(to_str(ok_f1.body), "h1-fallback", "h1 fallback body");

    let rf2 = httpc.new_request("GET", base11 + "/b");
    rf2.ca_path = "tests/tls/cert.pem";
    let res_f2 = c.send(rf2, dl);
    guard let ok_f2 = res_f2 else let e = err_of(res_f2) { die("h1 tls 2: " + e); }
    expect(ok_f2.proto, "HTTP/1.1", "h1 fallback proto 2");
    expect_int(st.h1_accepts, 1, "h1 tls pooled");
    println("h1 fallback ok");

    c.close_idle();
    expect_int(c.h2_count(), 0, "h2 pool cleared");
    expect_int(c.idle_count(), 0, "h1 pool cleared");
    println("h2 close_idle ok");

    net.close(lfd);
    net.close(lfd11);
    chan_recv(stop1);
    chan_recv(stop2);
}

main();
