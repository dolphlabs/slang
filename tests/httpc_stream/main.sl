// httpc streaming responses and streaming request bodies over HTTP/1.1.

import "net";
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
    lock: mutex,
}

fn bump_accepts(st: Stats) {
    mutex_lock(st.lock);
    st.accepts = st.accepts + 1;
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

fn find_crlf(b: bytes, from: int) -> int {
    let i = from;
    while i + 1 < len(b) {
        if b[i] == 13 && b[i + 1] == 10 {
            return i;
        }
        i = i + 1;
    }
    return -1;
}

fn hex_val(b: int) -> int {
    if b >= 48 && b <= 57 { return b - 48; }
    if b >= 97 && b <= 102 { return b - 97 + 10; }
    if b >= 65 && b <= 70 { return b - 65 + 10; }
    return -1;
}

fn parse_hex(s: str) -> int {
    let b = to_bytes(s);
    let n = 0;
    for ch in b {
        let v = hex_val(ch);
        if v < 0 { return -1; }
        n = n * 16 + v;
    }
    return n;
}

gc struct Req {
    method: str,
    path: str,
    head: str,
    body: bytes,
}

fn read_request(fd: i32, buf: bytes, dl: until) -> opt[Req] {
    let cur = buf;
    let sep = find_head_end(cur);
    while sep < 0 {
        let rr = net.recv_until(fd, 8192, dl);
        guard let g = rr else { return none; }
        if len(g) == 0 { return none; }
        cur = cur + g;
        sep = find_head_end(cur);
    }
    let raw_head = to_str(cur[0..sep]);
    let lines = strings.split(raw_head, "\r\n");
    let parts = strings.split(lines[0], " ");
    let method = parts[0];
    let path = parts[1];
    let low_head = strings.to_lower(raw_head);
    let rest = cur[sep + 4..];

    if strings.contains(low_head, "transfer-encoding: chunked") {
        let out = b"";
        while true {
            let eol = find_crlf(rest, 0);
            while eol < 0 {
                let rr = net.recv_until(fd, 8192, dl);
                guard let g = rr else { return none; }
                if len(g) == 0 { return none; }
                rest = rest + g;
                eol = find_crlf(rest, 0);
            }
            let sz = parse_hex(strings.trim(to_str(rest[0..eol])));
            rest = rest[eol + 2..];
            if sz == 0 {
                while len(rest) < 2 {
                    let rr = net.recv_until(fd, 8192, dl);
                    guard let g = rr else { return none; }
                    if len(g) == 0 { break; }
                    rest = rest + g;
                }
                if len(rest) >= 2 {
                    rest = rest[2..];
                }
                return some(Req { method: method, path: path, head: low_head, body: out });
            }
            while len(rest) < sz + 2 {
                let rr = net.recv_until(fd, 8192, dl);
                guard let g = rr else { return none; }
                if len(g) == 0 { return none; }
                rest = rest + g;
            }
            out = out + rest[0..sz];
            rest = rest[sz + 2..];
        }
    }

    let cl = 0;
    for l in lines {
        let ll = strings.to_lower(l);
        if strings.has_prefix(ll, "content-length:") {
            let v = strings.trim(strings.slice(ll, len("content-length:"), len(ll)));
            if let n = to_int(v) {
                cl = n;
            }
        }
    }
    while len(rest) < cl {
        let rr = net.recv_until(fd, 8192, dl);
        guard let g = rr else { return none; }
        if len(g) == 0 { return none; }
        rest = rest + g;
    }
    return some(Req { method: method, path: path, head: low_head, body: rest[0..cl] });
}

fn serve_conn(fd: i32, gate: chan[bool]) {
    let dl = until_of(time.mono() + 5000000000);
    while true {
        let rr = read_request(fd, b"", dl);
        guard let req = rr else {
            net.close(fd);
            return;
        }
        if req.path == "/chunked-gated" {
            let head = "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\nX-Stream: yes\r\n\r\n6\r\nfirst-\r\n";
            let sr = net.send_until(fd, to_bytes(head), dl);
            guard let _n = sr else { net.close(fd); return; }
            // Wait until the client proves it read "first-" before sending the rest.
            chan_recv(gate);
            let tail = "6\r\nsecond\r\n0\r\nX-Trailer: ignored\r\n\r\n";
            let sr2 = net.send_until(fd, to_bytes(tail), dl);
            guard let _n2 = sr2 else { net.close(fd); return; }
        } else if req.path == "/cl-stream" {
            let body = "fixed-length-stream";
            let resp = "HTTP/1.1 200 OK\r\nContent-Length: " + to_str(len(body)) + "\r\n\r\n" + body;
            let sr = net.send_until(fd, to_bytes(resp), dl);
            guard let _n = sr else { net.close(fd); return; }
        } else if req.path == "/early-close" {
            let resp = "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n5\r\npart1\r\n";
            let _s = net.send_until(fd, to_bytes(resp), dl);
            net.close(fd);
            return;
        } else if req.path == "/upload-chunked" {
            let msg = "chunked-len=" + to_str(len(req.body)) + ":" + to_str(req.body);
            let resp = "HTTP/1.1 200 OK\r\nContent-Length: " + to_str(len(msg)) + "\r\n\r\n" + msg;
            let _s = net.send_until(fd, to_bytes(resp), dl);
        } else if req.path == "/upload-fixed" {
            let msg = "fixed:" + to_str(req.body);
            let resp = "HTTP/1.1 200 OK\r\nContent-Length: " + to_str(len(msg)) + "\r\n\r\n" + msg;
            let _s = net.send_until(fd, to_bytes(resp), dl);
        } else if req.path == "/redir" {
            let resp = "HTTP/1.1 302 Found\r\nLocation: /final\r\nContent-Length: 4\r\n\r\ngo!!";
            let _s = net.send_until(fd, to_bytes(resp), dl);
        } else if req.path == "/final" {
            let resp = "HTTP/1.1 200 OK\r\nContent-Length: 10\r\n\r\n0123456789";
            let _s = net.send_until(fd, to_bytes(resp), dl);
        }
    }
}

fn accept_loop(lfd: i32, st: Stats, gate: chan[bool], stop: chan[bool]) {
    while true {
        let ar = net.accept(lfd);
        guard let fd = ar else {
            chan_send(stop, true);
            return;
        }
        bump_accepts(st);
        spawn serve_conn(fd, gate);
    }
}

fn send_chunks(ch: chan[bytes], a: bytes, b: bytes) {
    chan_send(ch, a);
    time.sleep(5000000);
    chan_send(ch, b);
    chan_close(ch);
}

fn main() {
    let lr = net.listen(0);
    guard let lfd = lr else let e = err_of(lr) { die("listen: " + e); }
    let pr = net.port(lfd);
    guard let port = pr else let e = err_of(pr) { die("port: " + e); }

    let st = Stats { accepts: 0, lock: make_mutex() };
    let gate: chan[bool] = make_chan(1);
    let stop: chan[bool] = make_chan(1);
    spawn accept_loop(lfd, st, gate, stop);

    let base = "http://127.0.0.1:" + to_str(port);
    let c = httpc.new_client();
    c.disable_proxy();
    let dl = until_of(time.mono() + 5000000000);

    // 1. Gated incremental chunked response + keep-alive pool reuse
    let r1 = c.open(httpc.new_request("GET", base + "/chunked-gated"), dl);
    guard let sr1 = r1 else let e = err_of(r1) { die("open 1: " + e); }
    expect(sr1.proto, "HTTP/1.1", "sr1 proto");
    expect(sr1.header("x-stream") ?? "", "yes", "sr1 header");

    let c1 = sr1.read(dl);
    guard let oc1 = c1 else let e = err_of(c1) { die("read 1: " + e); }
    guard let b1 = oc1 else { die("expected first chunk"); }
    expect(to_str(b1), "first-", "first chunk");

    // Release server to send second chunk + trailer + 0-chunk
    chan_send(gate, true);

    let got = b"";
    while true {
        let cn = sr1.read(dl);
        guard let oc = cn else let e = err_of(cn) { die("read rest: " + e); }
        guard let b = oc else { break; }
        got = got + b;
    }
    expect(to_str(got), "second", "second chunk");
    sr1.close();
    expect_int(c.idle_count(), 1, "pooled after stream EOF");
    println("chunked stream ok");

    // 2. Content-Length stream reuses pooled connection
    let r2 = c.open(httpc.new_request("GET", base + "/cl-stream"), dl);
    guard let sr2 = r2 else let e = err_of(r2) { die("open 2: " + e); }
    let all2 = sr2.read_all(1024, dl);
    guard let b2 = all2 else let e = err_of(all2) { die("read_all 2: " + e); }
    expect(to_str(b2), "fixed-length-stream", "cl body");
    expect_int(c.dials, 1, "dials after reuse");
    expect_int(c.reuses, 1, "reuses after cl stream");
    expect_int(st.accepts, 1, "accepts after reuse");
    println("stream reuse ok");

    // 3. Early close aborts unfinished HTTP/1.1 stream cleanly
    let r3 = c.open(httpc.new_request("GET", base + "/early-close"), dl);
    guard let sr3 = r3 else let e = err_of(r3) { die("open 3: " + e); }
    let c3 = sr3.read(dl);
    guard let oc3 = c3 else let e = err_of(c3) { die("read 3: " + e); }
    guard let b3 = oc3 else { die("expected part1"); }
    expect(to_str(b3), "part1", "early close part1");
    sr3.close();
    expect_int(c.idle_count(), 0, "aborted stream not pooled");
    println("early close ok");

    // 4. Chunked streaming request upload via chan[bytes]
    let up1: chan[bytes] = make_chan(4);
    let req4 = httpc.new_request("POST", base + "/upload-chunked");
    req4.set_body_stream(up1, -1);
    spawn send_chunks(up1, to_bytes("alpha-"), to_bytes("beta"));
    let r4 = c.send(req4, dl);
    guard let resp4 = r4 else let e = err_of(r4) { die("upload chunked: " + e); }
    expect(to_str(resp4.body), "chunked-len=10:alpha-beta", "chunked upload");
    println("chunked upload ok");

    // 5. Fixed Content-Length streaming request upload via chan[bytes]
    let up2: chan[bytes] = make_chan(4);
    let req5 = httpc.new_request("PUT", base + "/upload-fixed");
    req5.set_body_stream(up2, 11);
    spawn send_chunks(up2, to_bytes("hello "), to_bytes("world"));
    let r5 = c.open(req5, dl);
    guard let sr5 = r5 else let e = err_of(r5) { die("upload fixed: " + e); }
    let b5 = sr5.read_all(1024, dl);
    guard let body5 = b5 else let e = err_of(b5) { die("read fixed resp: " + e); }
    expect(to_str(body5), "fixed:hello world", "fixed upload");
    println("fixed upload ok");

    // 6. Redirect in client_open + max_bytes limit in read_all
    let r6 = c.open(httpc.new_request("GET", base + "/redir"), dl);
    guard let sr6 = r6 else let e = err_of(r6) { die("open 6: " + e); }
    if !strings.has_suffix(sr6.url, "/final") {
        die("bad final url: " + sr6.url);
    }
    let over = sr6.read_all(4, dl);
    if let _b = over { die("expected max_bytes error"); }
    println("redirect and cap ok");

    c.close_idle();
    net.close(lfd);
    chan_recv(stop);
}

main();
