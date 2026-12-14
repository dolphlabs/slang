// RFC 9114 HTTP/3 client over QUIC (net.quic_*).

import "net";
import "strings";
import "time";

pub gc struct Response {
    status: str,
    headers: [Header],
    body: bytes,
    trailers: [Header],
}

pub gc struct Client {
    conn: rawptr,
    ctrl_stream: rawptr,
    max_body: int,
    max_header_bytes: int,
    goaway_id: int,
    closed: bool,
    uni_done: chan[bool],
}

fn client_handle_uni_stream(c: Client, s: rawptr) {
    let dl = until_of(time.mono() + 5000000000);
    let tr = varint_read_stream(s, dl);
    guard let st_opt = tr else |_e| {
        net.quic_stream_close(s);
        return;
    }
    guard let stype = st_opt else {
        net.quic_stream_close(s);
        return;
    }
    if stype == STREAM_CONTROL {
        while !c.closed {
            let fr = read_frame(s, c.max_header_bytes, until_of(time.mono() + 50000000));
            guard let f_opt = fr else |e| {
                if e == "timeout" { continue; }
                break;
            }
            guard let f = f_opt else { break; }
            if f.ftype == F_GOAWAY {
                if let vr = varint_decode(f.payload, 0) {
                    c.goaway_id = vr.value;
                }
            }
            // Ignore SETTINGS and unknown/GREASE frames per RFC 9114 §9.
        }
    }
    net.quic_stream_close(s);
}

fn client_accept_uni_loop(c: Client) {
    let sub_done: chan[bool] = make_chan(16);
    let active = 0;
    while !c.closed {
        let sr = net.quic_accept_stream(c.conn, until_of(time.mono() + 50000000));
        guard let s = sr else |e| {
            if e == "timeout" {
                continue;
            }
            break;
        }
        if net.quic_stream_is_uni(s) {
            active = active + 1;
            spawn client_uni_wrapper(c, s, sub_done);
        } else {
            net.quic_stream_reset(s, H3_STREAM_CREATION_ERROR);
            net.quic_stream_close(s);
        }
    }
    for _i in 0..active {
        let _w = chan_recv(sub_done);
    }
    chan_send(c.uni_done, true);
}

fn client_uni_wrapper(c: Client, s: rawptr, done: chan[bool]) {
    client_handle_uni_stream(c, s);
    chan_send(done, true);
}

// Connect to an HTTP/3 server over QUIC, negotiate ALPN "h3", and send
// the client control stream SETTINGS frame.
pub fn dial(host: str, port: int, ctx: rawptr, timeout_ns: int) -> result[Client, str] {
    if timeout_ns <= 0 {
        return err("http3: timeout must be positive");
    }
    let dl = until_of(time.mono() + timeout_ns);
    let cr = net.quic_dial(host, port, ctx, dl);
    guard let conn = cr else |e| { return err("http3 dial: " + e); }
    let alpn = net.quic_alpn(conn);
    if alpn != "h3" {
        net.quic_close(conn, H3_GENERAL_PROTOCOL_ERROR, "expected h3 ALPN");
        return err("http3 dial: ALPN was '" + alpn + "', expected 'h3'");
    }
    let csr = net.quic_open_stream(conn, 1);
    guard let ctrl = csr else |e| {
        net.quic_close(conn, H3_STREAM_CREATION_ERROR, "control stream");
        return err("http3 control stream: " + e);
    }
    guard let ctrl_type = varint_encode(STREAM_CONTROL) else |e| {
        net.quic_stream_close(ctrl);
        net.quic_close(conn, H3_INTERNAL_ERROR, "varint");
        return err(e);
    }
    let settings = encode_settings(DEFAULT_MAX_HEADER_BYTES);
    let wr = stream_write_all(ctrl, ctrl_type + settings, dl);
    guard let _w = wr else |e| {
        net.quic_stream_close(ctrl);
        net.quic_close(conn, H3_CLOSED_CRITICAL_STREAM, "settings write");
        return err("http3 settings: " + e);
    }
    let client = Client {
        conn: conn,
        ctrl_stream: ctrl,
        max_body: DEFAULT_MAX_BODY_BYTES,
        max_header_bytes: DEFAULT_MAX_HEADER_BYTES,
        goaway_id: -1,
        closed: false,
        uni_done: make_chan(1),
    };
    spawn client_accept_uni_loop(client);
    return ok(client);
}

// Send one HTTP/3 request on a fresh bidirectional QUIC stream and read
// the complete response (status, headers, body, and optional trailers).
pub fn request(
    c: Client,
    method: str,
    authority: str,
    path: str,
    headers: [Header],
    body: bytes,
    timeout_ns: int,
) -> result[Response, str] {
    if c.closed {
        return err("http3: client closed");
    }
    if timeout_ns <= 0 {
        return err("http3: timeout must be positive");
    }
    let dl = until_of(time.mono() + timeout_ns);
    let sr = net.quic_open_stream(c.conn, 0);
    guard let s = sr else |e| { return err("http3 open stream: " + e); }

    let req_hs: [Header] = [
        Header { name: ":method", value: method },
        Header { name: ":scheme", value: "https" },
        Header { name: ":authority", value: authority },
        Header { name: ":path", value: path },
    ];
    for h in headers {
        push(req_hs, h);
    }
    let qblk = qpack_encode(req_hs);
    let hfr = encode_frame(F_HEADERS, qblk);
    guard let hframe = hfr else |e| {
        net.quic_stream_close(s);
        return err(e);
    }
    let wire = hframe;
    if len(body) > 0 {
        let dfr = encode_frame(F_DATA, body);
        guard let dframe = dfr else |e| {
            net.quic_stream_close(s);
            return err(e);
        }
        wire = wire + dframe;
    }
    let wr = stream_write_all(s, wire, dl);
    guard let _w = wr else |e| {
        net.quic_stream_reset(s, H3_REQUEST_CANCELLED);
        net.quic_stream_close(s);
        return err("http3 write: " + e);
    }
    let cr = net.quic_stream_conclude(s);
    guard let _c = cr else |e| {
        net.quic_stream_reset(s, H3_REQUEST_CANCELLED);
        net.quic_stream_close(s);
        return err("http3 conclude: " + e);
    }

    let got_headers = false;
    let status = "";
    let resp_headers: [Header] = [];
    let resp_trailers: [Header] = [];
    let resp_body = b"";

    while true {
        let max_lim = c.max_body;
        if !got_headers {
            max_lim = c.max_header_bytes;
        }
        let fr = read_frame(s, max_lim, dl);
        guard let f_opt = fr else |e| {
            net.quic_stream_reset(s, H3_REQUEST_CANCELLED);
            net.quic_stream_close(s);
            return err("http3 read: " + e);
        }
        guard let f = f_opt else {
            break;
        }
        if f.ftype == F_HEADERS {
            let dr = qpack_decode(f.payload, DEFAULT_MAX_HEADERS);
            guard let hs = dr else |e| {
                net.quic_stream_reset(s, H3_MESSAGE_ERROR);
                net.quic_stream_close(s);
                return err(e);
            }
            if !got_headers {
                got_headers = true;
                for h in hs {
                    if h.name == ":status" {
                        status = h.value;
                    } else if !strings.has_prefix(h.name, ":") {
                        push(resp_headers, h);
                    }
                }
                if len(status) == 0 {
                    net.quic_stream_reset(s, H3_MESSAGE_ERROR);
                    net.quic_stream_close(s);
                    return err("http3: response missing :status");
                }
            } else {
                for h in hs {
                    if !strings.has_prefix(h.name, ":") {
                        push(resp_trailers, h);
                    }
                }
            }
        } else if f.ftype == F_DATA {
            if !got_headers {
                net.quic_stream_reset(s, H3_FRAME_UNEXPECTED);
                net.quic_stream_close(s);
                return err("http3: DATA before HEADERS");
            }
            if len(resp_body) + len(f.payload) > c.max_body {
                net.quic_stream_reset(s, H3_EXCESSIVE_LOAD);
                net.quic_stream_close(s);
                return err("http3: response body exceeds limit");
            }
            resp_body = resp_body + f.payload;
        }
        // Unknown and GREASE frame types are ignored per RFC 9114 §9.
    }
    net.quic_stream_close(s);
    if !got_headers {
        return err("http3: response stream ended without HEADERS");
    }
    return ok(Response {
        status: status,
        headers: resp_headers,
        body: resp_body,
        trailers: resp_trailers,
    });
}

pub fn get(c: Client, authority: str, path: str, timeout_ns: int) -> result[Response, str] {
    let empty_hs: [Header] = [];
    return request(c, "GET", authority, path, empty_hs, b"", timeout_ns);
}

pub fn close(c: Client) {
    if c.closed {
        return;
    }
    c.closed = true;
    let _u = chan_recv(c.uni_done);
    net.quic_stream_close(c.ctrl_stream);
    net.quic_close(c.conn, H3_NO_ERROR, "closed");
}
