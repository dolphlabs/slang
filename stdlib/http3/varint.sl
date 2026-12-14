// RFC 9000 §16 QUIC variable-length integers (62-bit unsigned).

import "net";

pub let VARINT_MAX = 4611686018427387903; // (1 << 62) - 1

pub gc struct VarintRes {
    value: int,
    next: int,
}

pub fn varint_encode(v: int) -> result[bytes, str] {
    if v < 0 || v > VARINT_MAX {
        return err("http3 varint: value out of range");
    }
    if v <= 63 {
        let out = b"\x00";
        out[0] = v;
        return ok(out);
    }
    if v <= 16383 {
        let out = b"\x00\x00";
        out[0] = 0x40 | ((v >> 8) & 0x3f);
        out[1] = v & 0xff;
        return ok(out);
    }
    if v <= 1073741823 {
        let out = b"\x00\x00\x00\x00";
        out[0] = 0x80 | ((v >> 24) & 0x3f);
        out[1] = (v >> 16) & 0xff;
        out[2] = (v >> 8) & 0xff;
        out[3] = v & 0xff;
        return ok(out);
    }
    let out = b"\x00\x00\x00\x00\x00\x00\x00\x00";
    out[0] = 0xc0 | ((v >> 56) & 0x3f);
    out[1] = (v >> 48) & 0xff;
    out[2] = (v >> 40) & 0xff;
    out[3] = (v >> 32) & 0xff;
    out[4] = (v >> 24) & 0xff;
    out[5] = (v >> 16) & 0xff;
    out[6] = (v >> 8) & 0xff;
    out[7] = v & 0xff;
    return ok(out);
}

pub fn varint_decode(b: bytes, off: int) -> result[VarintRes, str] {
    if off < 0 || off >= len(b) {
        return err("http3 varint: unexpected EOF");
    }
    let first = b[off] as int;
    let prefix = first >> 6;
    let length = 1 << prefix;
    if off + length > len(b) {
        return err("http3 varint: truncated");
    }
    let val = first & 0x3f;
    for i in 1..length {
        val = (val << 8) | (b[off + i] as int);
    }
    return ok(VarintRes { value: val, next: off + length });
}

pub fn stream_read_exact(stream: rawptr, n: int, dl: until) -> result[bytes, str] {
    if n <= 0 {
        return ok(b"");
    }
    let out = b"";
    while len(out) < n {
        let need = n - len(out);
        let r = net.quic_stream_read(stream, need, dl);
        guard let chunk = r else |e| { return err(e); }
        if len(chunk) == 0 {
            return err("http3: unexpected EOF");
        }
        out = out + chunk;
    }
    return ok(out);
}

pub fn stream_write_all(stream: rawptr, data: bytes, dl: until) -> result[bool, str] {
    let off = 0;
    while off < len(data) {
        let r = net.quic_stream_write(stream, data[off..len(data)], dl);
        guard let n = r else |e| { return err(e); }
        if n <= 0 {
            return err("http3: short write");
        }
        off = off + n;
    }
    return ok(true);
}

// Read one QUIC varint from a QUIC stream. Returns ok(none) on clean EOF
// before the first byte; returns err on a truncated varint or transport error.
pub fn varint_read_stream(stream: rawptr, dl: until) -> result[opt[int], str] {
    let no_v: opt[int] = none;
    let r = net.quic_stream_read(stream, 1, dl);
    guard let b0 = r else |e| { return err(e); }
    if len(b0) == 0 {
        return ok(no_v);
    }
    let first = b0[0] as int;
    let prefix = first >> 6;
    let length = 1 << prefix;
    let val = first & 0x3f;
    if length > 1 {
        let rest_r = stream_read_exact(stream, length - 1, dl);
        guard let rest = rest_r else |e| { return err(e); }
        for i in 0..len(rest) {
            val = (val << 8) | (rest[i] as int);
        }
    }
    return ok(some(val));
}
