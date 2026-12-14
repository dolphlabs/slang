// RFC 9114 HTTP/3 frame and stream definitions and framing helpers.

// Frame types (RFC 9114 §7.2)
pub let F_DATA = 0x00;
pub let F_HEADERS = 0x01;
pub let F_CANCEL_PUSH = 0x03;
pub let F_SETTINGS = 0x04;
pub let F_PUSH_PROMISE = 0x05;
pub let F_GOAWAY = 0x07;
pub let F_MAX_PUSH_ID = 0x0d;

// Unidirectional stream types (RFC 9114 §6.2 & RFC 9204 §4.2)
pub let STREAM_CONTROL = 0x00;
pub let STREAM_PUSH = 0x01;
pub let STREAM_QPACK_ENCODER = 0x02;
pub let STREAM_QPACK_DECODER = 0x03;

// Settings identifiers (RFC 9114 §7.2.4.1 & RFC 9204 §5)
pub let SETTINGS_QPACK_MAX_TABLE_CAPACITY = 0x01;
pub let SETTINGS_MAX_FIELD_SECTION_SIZE = 0x06;
pub let SETTINGS_QPACK_BLOCKED_STREAMS = 0x07;

// HTTP/3 error codes (RFC 9114 §8.1)
pub let H3_NO_ERROR = 0x100;
pub let H3_GENERAL_PROTOCOL_ERROR = 0x101;
pub let H3_INTERNAL_ERROR = 0x102;
pub let H3_STREAM_CREATION_ERROR = 0x103;
pub let H3_CLOSED_CRITICAL_STREAM = 0x104;
pub let H3_FRAME_UNEXPECTED = 0x105;
pub let H3_FRAME_ERROR = 0x106;
pub let H3_EXCESSIVE_LOAD = 0x107;
pub let H3_ID_ERROR = 0x108;
pub let H3_SETTINGS_ERROR = 0x109;
pub let H3_MISSING_SETTINGS = 0x10a;
pub let H3_REQUEST_REJECTED = 0x10b;
pub let H3_REQUEST_CANCELLED = 0x10c;
pub let H3_REQUEST_INCOMPLETE = 0x10d;
pub let H3_MESSAGE_ERROR = 0x10e;
pub let H3_CONNECT_ERROR = 0x10f;
pub let H3_VERSION_FALLBACK = 0x110;

pub let DEFAULT_MAX_HEADER_BYTES = 65536;
pub let DEFAULT_MAX_BODY_BYTES = 16777216;
pub let DEFAULT_MAX_HEADERS = 128;

pub gc struct Frame {
    ftype: int,
    payload: bytes,
}

// RFC 9114 §9: reserved GREASE frame types (0x1f * N + 0x21) must be ignored.
pub fn is_reserved_frame(ftype: int) -> bool {
    if ftype < 0x21 {
        return false;
    }
    return ((ftype - 0x21) % 0x1f) == 0;
}

pub fn encode_frame(ftype: int, payload: bytes) -> result[bytes, str] {
    let tr = varint_encode(ftype);
    guard let tb = tr else |e| { return err(e); }
    let lr = varint_encode(len(payload));
    guard let lb = lr else |e| { return err(e); }
    return ok(tb + lb + payload);
}

pub fn encode_settings(max_field_section_size: int) -> bytes {
    let payload = b"";
    if let k1 = varint_encode(SETTINGS_QPACK_MAX_TABLE_CAPACITY) {
        if let v1 = varint_encode(0) { payload = payload + k1 + v1; }
    }
    if let k2 = varint_encode(SETTINGS_QPACK_BLOCKED_STREAMS) {
        if let v2 = varint_encode(0) { payload = payload + k2 + v2; }
    }
    if max_field_section_size > 0 {
        if let k3 = varint_encode(SETTINGS_MAX_FIELD_SECTION_SIZE) {
            if let v3 = varint_encode(max_field_section_size) { payload = payload + k3 + v3; }
        }
    }
    guard let f = encode_frame(F_SETTINGS, payload) else |_e| { return b""; }
    return f;
}

pub fn encode_goaway(stream_id: int) -> bytes {
    guard let payload = varint_encode(stream_id) else |_e| { return b""; }
    guard let f = encode_frame(F_GOAWAY, payload) else |_e| { return b""; }
    return f;
}

// Read one HTTP/3 frame from a QUIC stream. Returns ok(none) on clean FIN.
pub fn read_frame(stream: rawptr, max_payload: int, dl: until) -> result[opt[Frame], str] {
    let no_f: opt[Frame] = none;
    let tr = varint_read_stream(stream, dl);
    guard let t_opt = tr else |e| { return err(e); }
    guard let ftype = t_opt else { return ok(no_f); }
    let lr = varint_read_stream(stream, dl);
    guard let l_opt = lr else |e| { return err(e); }
    guard let flen = l_opt else { return err("http3: truncated frame length"); }
    if flen > max_payload {
        return err("http3: frame payload exceeds limit");
    }
    let pr = stream_read_exact(stream, flen, dl);
    guard let payload = pr else |e| { return err(e); }
    return ok(some(Frame { ftype: ftype, payload: payload }));
}

// Format an Alt-Svc response header value advertising HTTP/3 on the given UDP port.
pub fn alt_svc_header(port: int, max_age_sec: int) -> str {
    return "h3=\":" + to_str(port) + "\"; ma=" + to_str(max_age_sec);
}
