import "builder";
import "http";
import "net";
import "strings";
import "time";

// Unified HTTP/1.1 + HTTP/2 TLS server (ALPN auto-dispatch, RFC 7301).
//
// Advertises "h2,http/1.1" on the server TLS context and dispatches each
// accepted TLS connection into either the concurrent HTTP/2 loop or an
// HTTP/1.1 keep-alive loop, exposing a single `http.Request` +
// `ResponseWriter` handler interface for both buffered and streaming
// responses.

pub gc struct ServerConfig {
    limits: Limits,
    read_timeout_ns: int,
    write_timeout_ns: int,
    idle_timeout_ns: int,
    max_body_bytes: int,
    max_conns: int,
}

pub fn default_server_config() -> ServerConfig {
    return ServerConfig {
        limits: default_limits(),
        read_timeout_ns: 15000000000,   // 15s
        write_timeout_ns: 15000000000,  // 15s
        idle_timeout_ns: 60000000000,   // 60s
        max_body_bytes: 16777216,       // 16 MiB
        max_conns: 0
    };
}

pub gc struct ResponseWriter {
    is_h2: bool,
    ssl: rawptr,
    peer: str,
    method: str,
    keep_alive: bool,
    write_ns: int,
    wch: chan[WMsg],
    stream: int,
    status: i32,
    headers: [Header],
    headers_sent: bool,
    chunked: bool,
    finished: bool,
    closed_err: bool,
}

fn new_h1_writer(ssl: rawptr, method: str, keep_alive: bool, peer: str,
                 write_ns: int) -> ResponseWriter {
    let empty_hs: [Header] = [];
    let dummy_wch: chan[WMsg] = make_chan(1);
    let wns = write_ns;
    if wns <= 0 {
        wns = 15000000000;
    }
    return ResponseWriter {
        is_h2: false,
        ssl: ssl,
        peer: peer,
        method: method,
        keep_alive: keep_alive,
        write_ns: wns,
        wch: dummy_wch,
        stream: 0,
        status: 200,
        headers: empty_hs,
        headers_sent: false,
        chunked: false,
        finished: false,
        closed_err: false
    };
}

fn new_h2_writer(wch: chan[WMsg], stream: int, method: str, peer: str,
                 write_ns: int) -> ResponseWriter {
    let empty_hs: [Header] = [];
    let wns = write_ns;
    if wns <= 0 {
        wns = 15000000000;
    }
    return ResponseWriter {
        is_h2: true,
        ssl: nullptr,
        peer: peer,
        method: method,
        keep_alive: true,
        write_ns: wns,
        wch: wch,
        stream: stream,
        status: 200,
        headers: empty_hs,
        headers_sent: false,
        chunked: false,
        finished: false,
        closed_err: false
    };
}

fn header_name_ok(nm: str) -> bool {
    if len(nm) == 0 {
        return false;
    }
    let b = to_bytes(nm);
    let i = 0;
    while i < len(b) {
        let c = b[i] as int;
        if c == 58 || c == 13 || c == 10 || c <= 32 {
            return false;
        }
        i = i + 1;
    }
    return true;
}

fn no_body_status(status: i32) -> bool {
    return status < 200 || status == 204 || status == 304;
}

fn has_header_name(hs: [Header], name_lower: str) -> bool {
    for h in hs {
        if h.name == name_lower {
            return true;
        }
    }
    return false;
}

fn hex_lower(n: int) -> str {
    if n == 0 {
        return "0";
    }
    let rev: [int] = [];
    let v = n;
    while v > 0 {
        let rem = v % 16;
        if rem < 10 {
            push(rev, 48 + rem);
        } else {
            push(rev, 87 + rem);
        }
        v = v / 16;
    }
    let out = strings.bytes_zero(len(rev));
    let i = 0;
    let k = len(rev) - 1;
    while k >= 0 {
        out[i] = rev[k];
        i = i + 1;
        k = k - 1;
    }
    return to_str(out);
}

fn tls_send_all(ssl: rawptr, data: bytes, write_ns: int) -> result[bool, str] {
    if len(data) == 0 {
        return ok(true);
    }
    let sr = net.tls_send_until(ssl, data, until_of(time.mono() + write_ns));
    guard let _n = sr else let e = err_of(sr) {
        return err(e);
    }
    return ok(true);
}

fn h2_sync_send(wch: chan[WMsg], stream: int, body: bytes,
                end_stream: bool) -> result[bool, str] {
    let ack: chan[bool] = make_chan(1);
    chan_send(wch, stream_data_sync_msg(stream, body, end_stream, ack));
    let ar = chan_recv(ack);
    guard let sent = ar else {
        return err("stream writer closed");
    }
    if !sent {
        return err("stream closed");
    }
    return ok(true);
}

impl ResponseWriter {
    pub fn proto(self: ResponseWriter) -> str {
        if self.is_h2 {
            return "HTTP/2.0";
        }
        return "HTTP/1.1";
    }

    pub fn peer_addr(self: ResponseWriter) -> str {
        return self.peer;
    }

    pub fn set_header(self: ResponseWriter, name: str, value: str) {
        if self.headers_sent || self.finished {
            return;
        }
        let nm = strings.to_lower(http.clean_field(name));
        if !header_name_ok(nm) {
            return;
        }
        let clean_v = http.clean_field(value);
        let kept: [Header] = [];
        let inserted = false;
        for h in self.headers {
            if h.name == nm {
                if !inserted {
                    push(kept, Header { name: nm, value: clean_v });
                    inserted = true;
                }
            } else {
                push(kept, h);
            }
        }
        if !inserted {
            push(kept, Header { name: nm, value: clean_v });
        }
        self.headers = kept;
    }

    pub fn add_header(self: ResponseWriter, name: str, value: str) {
        if self.headers_sent || self.finished {
            return;
        }
        let nm = strings.to_lower(http.clean_field(name));
        if !header_name_ok(nm) {
            return;
        }
        push(self.headers, Header { name: nm, value: http.clean_field(value) });
    }

    pub fn write_header(self: ResponseWriter, status: int) -> result[bool, str] {
        if self.headers_sent {
            return ok(true);
        }
        if self.closed_err {
            return err("response writer closed");
        }
        let st = status as i32;
        if st < 100 || st > 999 {
            st = 500;
        }
        self.status = st;
        self.headers_sent = true;

        let no_body = no_body_status(st);
        let is_head = self.method == "HEAD";
        let end_stream = no_body || is_head;

        if self.is_h2 {
            chan_send(self.wch, stream_open_response_msg(
                self.stream, to_str(st), self.headers, end_stream));
            if end_stream {
                self.finished = true;
            }
            return ok(true);
        }

        let bb = builder.new_bytes();
        bb.write_str("HTTP/1.1 ");
        bb.write_str(to_str(st));
        bb.write_str(" ");
        bb.write_str(http.reason_phrase(st));
        bb.write_str("\r\n");

        let has_date = false;
        let has_cl = false;
        for h in self.headers {
            if h.name == "transfer-encoding" {
                continue;
            }
            if h.name == "connection" {
                if strings.to_lower(h.value) == "close" {
                    self.keep_alive = false;
                }
                continue;
            }
            if no_body && h.name == "content-length" {
                continue;
            }
            if h.name == "date" {
                has_date = true;
            } else if h.name == "content-length" {
                has_cl = true;
            }
            bb.write_str(h.name);
            bb.write_str(": ");
            bb.write_str(h.value);
            bb.write_str("\r\n");
        }
        if !has_date {
            bb.write_str("date: ");
            bb.write_str(time.http_date());
            bb.write_str("\r\n");
        }
        if end_stream || has_cl {
            self.chunked = false;
        } else {
            self.chunked = true;
            bb.write_str("transfer-encoding: chunked\r\n");
        }
        bb.write_str("connection: ");
        if self.keep_alive {
            bb.write_str("keep-alive\r\n\r\n");
        } else {
            bb.write_str("close\r\n\r\n");
        }

        let sr = tls_send_all(self.ssl, bb.finish(), self.write_ns);
        guard let _s = sr else let e = err_of(sr) {
            self.closed_err = true;
            self.finished = true;
            return err(e);
        }
        if end_stream {
            self.finished = true;
        }
        return ok(true);
    }

    pub fn write(self: ResponseWriter, chunk: bytes) -> result[int, str] {
        if self.closed_err {
            return err("response writer closed");
        }
        if self.finished {
            return ok(0);
        }
        if !self.headers_sent {
            let hr = self.write_header(self.status as int);
            guard let _h = hr else let e = err_of(hr) {
                return err(e);
            }
        }
        if self.finished || len(chunk) == 0 {
            return ok(0);
        }
        if self.is_h2 {
            let sr = h2_sync_send(self.wch, self.stream, chunk, false);
            guard let _s = sr else let e = err_of(sr) {
                self.closed_err = true;
                self.finished = true;
                return err(e);
            }
            return ok(len(chunk));
        }
        let wire = chunk;
        if self.chunked {
            wire = to_bytes(hex_lower(len(chunk)) + "\r\n") + chunk + b"\r\n";
        }
        let sr = tls_send_all(self.ssl, wire, self.write_ns);
        guard let _s = sr else let e = err_of(sr) {
            self.closed_err = true;
            self.finished = true;
            return err(e);
        }
        return ok(len(chunk));
    }

    pub fn finish(self: ResponseWriter) -> result[bool, str] {
        if self.finished {
            return ok(!self.closed_err);
        }
        if self.closed_err {
            self.finished = true;
            return err("response writer closed");
        }
        if !self.headers_sent {
            if self.is_h2 {
                self.headers_sent = true;
                self.finished = true;
                chan_send(self.wch, stream_open_response_msg(
                    self.stream, to_str(self.status), self.headers, true));
                return ok(true);
            }
            if self.method != "HEAD" && !no_body_status(self.status) &&
               !has_header_name(self.headers, "content-length") {
                self.add_header("content-length", "0");
            }
            let hr = self.write_header(self.status as int);
            self.finished = true;
            guard let _h = hr else let e = err_of(hr) {
                return err(e);
            }
            return ok(true);
        }
        self.finished = true;
        if self.is_h2 {
            let sr = h2_sync_send(self.wch, self.stream, b"", true);
            guard let _s = sr else let e = err_of(sr) {
                self.closed_err = true;
                return err(e);
            }
            return ok(true);
        }
        if self.chunked {
            let sr = tls_send_all(self.ssl, b"0\r\n\r\n", self.write_ns);
            guard let _s = sr else let e = err_of(sr) {
                self.closed_err = true;
                return err(e);
            }
        }
        return ok(true);
    }

    pub fn abort(self: ResponseWriter) {
        self.closed_err = true;
        self.finished = true;
        if self.is_h2 {
            chan_send(self.wch, stream_drop_msg(self.stream));
            send_reset(self.wch, self.stream, E_INTERNAL_ERROR);
        }
    }

    pub fn respond(self: ResponseWriter, resp: http.Response)
            -> result[bool, str] {
        if self.headers_sent || self.finished {
            return err("headers already sent");
        }
        if self.closed_err {
            return err("response writer closed");
        }
        self.headers_sent = true;
        self.finished = true;
        self.status = resp.status;

        if self.is_h2 {
            let extra: [Header] = [];
            for h in self.headers {
                if !strings.has_prefix(h.name, ":") &&
                   h.name != "content-length" &&
                   !http.is_hop_by_hop(h.name) {
                    push(extra, h);
                }
            }
            if len(resp.location) > 0 {
                push(extra, Header { name: "location",
                                     value: http.clean_field(resp.location) });
            } else if len(resp.content_type) > 0 {
                push(extra, Header { name: "content-type",
                                     value: http.clean_field(resp.content_type) });
            }
            for line in resp.extra {
                let lb = to_bytes(line);
                let col = 0;
                while col < len(lb) && lb[col] != 58 {
                    col = col + 1;
                }
                if col == 0 || col >= len(lb) {
                    continue;
                }
                let nm = strings.from_bytes_lower(lb, 0, col);
                let v = col + 1;
                while v < len(lb) && (lb[v] == 32 || lb[v] == 9) {
                    v = v + 1;
                }
                let val = http.clean_field(strings.from_bytes(lb, v, len(lb)));
                if !header_name_ok(nm) || strings.has_prefix(nm, ":") ||
                   nm == "content-length" || http.is_hop_by_hop(nm) {
                    continue;
                }
                push(extra, Header { name: nm, value: val });
            }
            let st_str = to_str(resp.status);
            if self.method == "HEAD" || no_body_status(resp.status) {
                if self.method == "HEAD" && !no_body_status(resp.status) {
                    push(extra, Header { name: "content-length",
                                         value: to_str(len(resp.body)) });
                }
                chan_send(self.wch, stream_open_response_msg(
                    self.stream, st_str, extra, true));
                return ok(true);
            }
            chan_send(self.wch, response_msg(self.stream, st_str, extra,
                                              resp.body));
            return ok(true);
        }

        let r = resp;
        for h in self.headers {
            if h.name == "connection" {
                if strings.to_lower(h.value) == "close" {
                    self.keep_alive = false;
                }
                continue;
            }
            if h.name == "content-length" || h.name == "transfer-encoding" {
                continue;
            }
            r = http.with_header(r, h.name, h.value);
        }
        let conn_hdr = http.resp_header(r, "connection");
        if let cv = conn_hdr {
            if strings.to_lower(cv) == "close" {
                self.keep_alive = false;
            }
        }
        if !self.keep_alive {
            r = http.without_header(r, "connection");
            r = http.with_header(r, "connection", "close");
        }
        let wire = http.serialize_for(r, self.method != "HEAD");
        let sr = tls_send_all(self.ssl, wire, self.write_ns);
        guard let _s = sr else let e = err_of(sr) {
            self.closed_err = true;
            return err(e);
        }
        return ok(true);
    }
}

fn req_to_http(r: Req) -> http.Request {
    let bb = builder.new_bytes();
    let has_host = false;
    for h in r.headers {
        if h.name == "host" {
            has_host = true;
            break;
        }
    }
    if !has_host && len(r.authority) > 0 {
        bb.write_str("host: ");
        bb.write_str(http.clean_field(r.authority));
        bb.write_str("\r\n");
    }
    for h in r.headers {
        if strings.has_prefix(h.name, ":") {
            continue;
        }
        let nm = http.clean_field(strings.to_lower(h.name));
        if !header_name_ok(nm) {
            continue;
        }
        bb.write_str(nm);
        bb.write_str(": ");
        bb.write_str(http.clean_field(h.value));
        bb.write_str("\r\n");
    }
    return http.Request {
        method: r.method,
        path: r.path,
        version: "HTTP/2.0",
        raw_headers: bb.finish(),
        body: r.body
    };
}

fn run_writer_joined(t: Transport, wch: chan[WMsg], write_ns: int,
                     done: chan[bool]) {
    writer_task(t, wch, write_ns);
    chan_send(done, true);
}

fn run_h2_handler[C](ctx: C, handler: fn(C, http.Request, ResponseWriter),
                     req: http.Request, w: ResponseWriter, g: chan[bool]) {
    handler(ctx, req, w);
    let _f = w.finish();
    gate_leave(g);
}

fn serve_h2_conn[C](ssl: rawptr, peer: str, cfg: ServerConfig, ctx: C,
                    handler: fn(C, http.Request, ResponseWriter)) {
    let t = transport_tls(ssl);
    let cn = conn_new();
    let rd = reader_new();
    let wch: chan[WMsg] = make_chan(64);
    let wdone: chan[bool] = make_chan(1);
    let nmax = cfg.limits.max_concurrent;
    if nmax < 1 {
        nmax = 1;
    }
    let g = gate(nmax);
    spawn run_writer_joined(t, wch, cfg.limits.write, wdone);

    let pr = accept_preface(rd, t, wch,
                            until_of(time.mono() + cfg.limits.handshake));
    guard let _p = pr else {
        chan_close(wch);
        chan_recv(wdone);
        tr_close(t);
        return;
    }

    let last_sid = 0;
    while true {
        let rr = read_request(cn, rd, t, wch, cfg.limits);
        guard let r = rr else {
            gate_drain(g, nmax);
            if !cn.gone {
                send_goaway(wch, last_sid, E_NO_ERROR, "closing");
            }
            chan_close(wch);
            chan_recv(wdone);
            tr_close(t);
            return;
        }
        last_sid = r.stream;
        gate_enter(g);
        let hreq = req_to_http(r);
        let w = new_h2_writer(wch, r.stream, r.method, peer,
                              cfg.write_timeout_ns);
        spawn run_h2_handler(ctx, handler, hreq, w, g);
    }
}

fn send_h1_error(ssl: rawptr, status: i32, msg: str, write_ns: int) {
    let resp = http.text_response(status, http.reason_phrase(status),
                                  "text/plain; charset=utf-8", msg);
    resp = http.with_header(resp, "connection", "close");
    let _sr = tls_send_all(ssl, http.serialize(resp), write_ns);
}

fn serve_h1_tls_conn[C](ssl: rawptr, peer: str, cfg: ServerConfig, ctx: C,
                        handler: fn(C, http.Request, ResponseWriter)) {
    let read_ns = cfg.read_timeout_ns;
    if read_ns <= 0 {
        read_ns = 15000000000;
    }
    let write_ns = cfg.write_timeout_ns;
    if write_ns <= 0 {
        write_ns = 15000000000;
    }
    let idle_ns = cfg.idle_timeout_ns;
    if idle_ns <= 0 {
        idle_ns = 60000000000;
    }

    let buf = b"";
    while true {
        let in_req = len(buf) > 0;
        let dl = until_of(time.mono() + idle_ns);
        if in_req {
            dl = until_of(time.mono() + read_ns);
        }

        let got: opt[http.Request] = none;
        while true {
            let pr = http.parse_stream(buf, cfg.max_body_bytes);
            guard let oinc = pr else let e = err_of(pr) {
                if e == "body too large" {
                    send_h1_error(ssl, 413, e, write_ns);
                } else {
                    send_h1_error(ssl, 400, e, write_ns);
                }
                net.tls_close(ssl);
                return;
            }
            if let inc = oinc {
                buf = buf[inc.filled..];
                got = some(inc.req);
                break;
            }
            let rr = net.tls_recv_until(ssl, 16384, dl);
            guard let chunk = rr else let re = err_of(rr) {
                if in_req && is_timeout(re) {
                    send_h1_error(ssl, 408, "request timeout", write_ns);
                }
                net.tls_close(ssl);
                return;
            }
            if len(chunk) == 0 {
                net.tls_close(ssl);
                return;
            }
            buf = buf + chunk;
            if !in_req {
                in_req = true;
                dl = until_of(time.mono() + read_ns);
            }
        }

        guard let req = got else {
            net.tls_close(ssl);
            return;
        }
        let keep = !http.wants_close(req);
        let w = new_h1_writer(ssl, req.method, keep, peer, write_ns);
        handler(ctx, req, w);
        let _f = w.finish();
        if !w.keep_alive || w.closed_err {
            net.tls_close(ssl);
            return;
        }
    }
}

pub fn serve_tls_conn[C](ssl: rawptr, peer: str, cfg: ServerConfig, ctx: C,
                         handler: fn(C, http.Request, ResponseWriter)) {
    let alpn = net.tls_alpn(ssl);
    if alpn_is_h2(alpn) {
        serve_h2_conn(ssl, peer, cfg, ctx, handler);
        return;
    }
    serve_h1_tls_conn(ssl, peer, cfg, ctx, handler);
}

fn accept_and_serve[C](cfd: i32, sctx: rawptr, cfg: ServerConfig, ctx: C,
                       handler: fn(C, http.Request, ResponseWriter),
                       use_limit: bool, lim_ch: chan[bool]) {
    let hs_ns = cfg.limits.handshake;
    if hs_ns <= 0 {
        hs_ns = 10000000000;
    }
    let sr = net.tls_accept_fd(cfd, sctx, until_of(time.mono() + hs_ns));
    guard let ssl = sr else {
        net.close(cfd);
        if use_limit {
            gate_leave(lim_ch);
        }
        return;
    }
    let peer = net.tls_peer(ssl);
    serve_tls_conn(ssl, peer, cfg, ctx, handler);
    if use_limit {
        gate_leave(lim_ch);
    }
}

// Listens on `lfd` using TLS server context `sctx`, configures ALPN
// ("h2,http/1.1"), accepts connections concurrently, and dispatches both
// HTTP/2 and HTTP/1.1 traffic into `handler`.
pub fn serve_tls[C](lfd: i32, sctx: rawptr, cfg: ServerConfig, ctx: C,
                    handler: fn(C, http.Request, ResponseWriter))
                    -> result[bool, str] {
    let ar = net.tls_ctx_alpn(sctx, "h2,http/1.1");
    guard let _a = ar else let e = err_of(ar) {
        return err("tls alpn: " + e);
    }
    let use_limit = cfg.max_conns > 0;
    let lim_ch: chan[bool] = make_chan(1);
    if use_limit {
        lim_ch = gate(cfg.max_conns);
    }
    while true {
        let cr = net.accept(lfd);
        guard let cfd = cr else {
            return ok(true);
        }
        if use_limit {
            gate_enter(lim_ch);
        }
        spawn accept_and_serve(cfd, sctx, cfg, ctx, handler, use_limit, lim_ch);
    }
    return ok(true);
}

fn invoke_plain_handler(h: fn(http.Request, ResponseWriter),
                        req: http.Request, w: ResponseWriter) {
    h(req, w);
}

// Convenience wrapper around `serve_tls` for stateless handlers that do not
// take an explicit context argument.
pub fn serve_tls_fn(lfd: i32, sctx: rawptr, cfg: ServerConfig,
                    handler: fn(http.Request, ResponseWriter))
                    -> result[bool, str] {
    return serve_tls(lfd, sctx, cfg, handler, invoke_plain_handler);
}
