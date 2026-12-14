// RFC 9114 HTTP/3 server over QUIC (net.quic_*).

import "net";
import "strings";
import "time";

pub gc struct Req {
    stream_id: int,
    method: str,
    scheme: str,
    authority: str,
    path: str,
    headers: [Header],
    body: bytes,
    trailers: [Header],
}

pub gc struct Resp {
    status: str,
    headers: [Header],
    body: bytes,
    trailers: [Header],
}

pub gc struct Server {
    listener: rawptr,
    port: int,
    max_body: int,
    max_header_bytes: int,
    closed: bool,
}

pub fn listen(host: str, port: int, ctx: rawptr) -> result[Server, str] {
    let lr = net.quic_listen(host, port, ctx);
    guard let l = lr else |e| { return err("http3 listen: " + e); }
    let bound_port = net.quic_listener_port(l);
    return ok(Server {
        listener: l,
        port: bound_port,
        max_body: DEFAULT_MAX_BODY_BYTES,
        max_header_bytes: DEFAULT_MAX_HEADER_BYTES,
        closed: false,
    });
}

pub fn close_server(srv: Server) {
    if srv.closed {
        return;
    }
    srv.closed = true;
    net.quic_listener_close(srv.listener);
}

gc struct ConnState {
    closed: bool,
}

fn server_handle_uni(cs: ConnState, s: rawptr, max_header_bytes: int, done: chan[bool]) {
    let dl = until_of(time.mono() + 5000000000);
    let tr = varint_read_stream(s, dl);
    guard let st_opt = tr else |_e| {
        net.quic_stream_close(s);
        chan_send(done, true);
        return;
    }
    guard let stype = st_opt else {
        net.quic_stream_close(s);
        chan_send(done, true);
        return;
    }
    if stype == STREAM_CONTROL {
        while !cs.closed {
            let fr = read_frame(s, max_header_bytes, until_of(time.mono() + 50000000));
            guard let f_opt = fr else |e| {
                if e == "timeout" { continue; }
                break;
            }
            guard let _f = f_opt else { break; }
        }
    }
    net.quic_stream_close(s);
    chan_send(done, true);
}

fn server_req_wrapper(srv: Server, s: rawptr, handler: fn(Req) -> Resp, done: chan[bool]) {
    server_handle_request(srv, s, handler);
    chan_send(done, true);
}

fn server_handle_request(srv: Server, s: rawptr, handler: fn(Req) -> Resp) {
    let dl = until_of(time.mono() + 30000000000);
    let sid = net.quic_stream_id(s);

    let got_headers = false;
    let method = "";
    let scheme = "";
    let authority = "";
    let path = "";
    let req_headers: [Header] = [];
    let req_trailers: [Header] = [];
    let req_body = b"";

    while true {
        let lim = srv.max_body;
        if !got_headers {
            lim = srv.max_header_bytes;
        }
        let fr = read_frame(s, lim, dl);
        guard let f_opt = fr else |_e| {
            net.quic_stream_reset(s, H3_REQUEST_INCOMPLETE);
            net.quic_stream_close(s);
            return;
        }
        guard let f = f_opt else {
            break;
        }
        if f.ftype == F_HEADERS {
            let dr = qpack_decode(f.payload, DEFAULT_MAX_HEADERS);
            guard let hs = dr else |_e| {
                net.quic_stream_reset(s, H3_MESSAGE_ERROR);
                net.quic_stream_close(s);
                return;
            }
            if !got_headers {
                got_headers = true;
                for h in hs {
                    if h.name == ":method" {
                        method = h.value;
                    } else if h.name == ":scheme" {
                        scheme = h.value;
                    } else if h.name == ":authority" {
                        authority = h.value;
                    } else if h.name == ":path" {
                        path = h.value;
                    } else if !strings.has_prefix(h.name, ":") {
                        push(req_headers, h);
                    }
                }
            } else {
                for h in hs {
                    if !strings.has_prefix(h.name, ":") {
                        push(req_trailers, h);
                    }
                }
            }
        } else if f.ftype == F_DATA {
            if !got_headers {
                net.quic_stream_reset(s, H3_FRAME_UNEXPECTED);
                net.quic_stream_close(s);
                return;
            }
            if len(req_body) + len(f.payload) > srv.max_body {
                net.quic_stream_reset(s, H3_EXCESSIVE_LOAD);
                net.quic_stream_close(s);
                return;
            }
            req_body = req_body + f.payload;
        }
    }

    if !got_headers || len(method) == 0 || len(path) == 0 {
        net.quic_stream_reset(s, H3_MESSAGE_ERROR);
        net.quic_stream_close(s);
        return;
    }

    let req = Req {
        stream_id: sid,
        method: method,
        scheme: scheme,
        authority: authority,
        path: path,
        headers: req_headers,
        body: req_body,
        trailers: req_trailers,
    };
    let resp = handler(req);
    let status = resp.status;
    if len(status) == 0 {
        status = "200";
    }

    let out_hs: [Header] = [Header { name: ":status", value: status }];
    for h in resp.headers {
        push(out_hs, h);
    }
    guard let hframe = encode_frame(F_HEADERS, qpack_encode(out_hs)) else |_e| {
        net.quic_stream_reset(s, H3_INTERNAL_ERROR);
        net.quic_stream_close(s);
        return;
    }
    let wire = hframe;
    if len(resp.body) > 0 {
        guard let dframe = encode_frame(F_DATA, resp.body) else |_e| {
            net.quic_stream_reset(s, H3_INTERNAL_ERROR);
            net.quic_stream_close(s);
            return;
        }
        wire = wire + dframe;
    }
    if len(resp.trailers) > 0 {
        guard let tframe = encode_frame(F_HEADERS, qpack_encode(resp.trailers)) else |_e| {
            net.quic_stream_reset(s, H3_INTERNAL_ERROR);
            net.quic_stream_close(s);
            return;
        }
        wire = wire + tframe;
    }
    let _w = stream_write_all(s, wire, dl);
    let _c = net.quic_stream_conclude(s);
    net.quic_stream_close(s);
}

fn server_run_conn(srv: Server, conn: rawptr, handler: fn(Req) -> Resp) {
    let dl = until_of(time.mono() + 5000000000);
    // Open server control stream and send SETTINGS.
    let csr = net.quic_open_stream(conn, 1);
    guard let ctrl = csr else |_e| {
        net.quic_close(conn, H3_STREAM_CREATION_ERROR, "control stream");
        return;
    }
    if let ctrl_type = varint_encode(STREAM_CONTROL) {
        let _w = stream_write_all(ctrl, ctrl_type + encode_settings(srv.max_header_bytes), dl);
    }

    let cs = ConnState { closed: false };
    let child_done: chan[bool] = make_chan(64);
    let active = 0;

    while !srv.closed {
        let sr = net.quic_accept_stream(conn, until_of(time.mono() + 100000000));
        guard let s = sr else |e| {
            if e == "timeout" {
                continue;
            }
            break;
        }
        active = active + 1;
        if net.quic_stream_is_uni(s) {
            spawn server_handle_uni(cs, s, srv.max_header_bytes, child_done);
        } else {
            spawn server_req_wrapper(srv, s, handler, child_done);
        }
    }
    cs.closed = true;
    for _i in 0..active {
        let _w = chan_recv(child_done);
    }
    net.quic_stream_close(ctrl);
    net.quic_close(conn, H3_NO_ERROR, "bye");
}

// Accept and serve HTTP/3 connections until close_server(srv) is called.
pub fn serve_fn(srv: Server, handler: fn(Req) -> Resp) {
    while !srv.closed {
        let ar = net.quic_accept(srv.listener, until_of(time.mono() + 1000000000));
        guard let conn = ar else |e| {
            if e == "timeout" {
                continue;
            }
            break;
        }
        spawn server_run_conn(srv, conn, handler);
    }
}

// Accept and serve a single HTTP/3 connection until it closes (useful in tests).
pub fn serve_one_conn(srv: Server, timeout_ns: int, handler: fn(Req) -> Resp) -> result[bool, str] {
    let ar = net.quic_accept(srv.listener, until_of(time.mono() + timeout_ns));
    guard let conn = ar else |e| { return err(e); }
    server_run_conn(srv, conn, handler);
    return ok(true);
}
