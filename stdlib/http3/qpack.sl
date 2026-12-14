// RFC 9204 QPACK header compression (static table + Huffman decoding +
// literal field lines; operates with dynamic table capacity 0 so encoder/
// decoder streams never introduce head-of-line blocking).

import "http2";

pub gc struct Header {
    name: str,
    value: str,
}

// RFC 9204 Appendix A: 99 static table entries (indices 0..98).
fn qpack_static_name(idx: int) -> str {
    if idx == 0 { return ":authority"; }
    if idx == 1 { return ":path"; }
    if idx == 2 { return "age"; }
    if idx == 3 { return "content-disposition"; }
    if idx == 4 { return "content-length"; }
    if idx == 5 { return "cookie"; }
    if idx == 6 { return "date"; }
    if idx == 7 { return "etag"; }
    if idx == 8 { return "if-modified-since"; }
    if idx == 9 { return "if-none-match"; }
    if idx == 10 { return "last-modified"; }
    if idx == 11 { return "link"; }
    if idx == 12 { return "location"; }
    if idx == 13 { return "referer"; }
    if idx == 14 { return "set-cookie"; }
    if idx >= 15 && idx <= 21 { return ":method"; }
    if idx == 22 || idx == 23 { return ":scheme"; }
    if idx >= 24 && idx <= 28 { return ":status"; }
    if idx == 29 || idx == 30 { return "accept"; }
    if idx == 31 || idx == 32 { return "accept-encoding"; }
    if idx == 33 { return "accept-ranges"; }
    if idx == 34 { return "access-control-allow-headers"; }
    if idx == 35 { return "access-control-allow-origin"; }
    if idx >= 36 && idx <= 41 { return "cache-control"; }
    if idx == 42 || idx == 43 { return "content-encoding"; }
    if idx >= 44 && idx <= 54 { return "content-type"; }
    if idx == 55 { return "range"; }
    if idx >= 56 && idx <= 58 { return "strict-transport-security"; }
    if idx == 59 || idx == 60 { return "vary"; }
    if idx == 61 { return "x-content-type-options"; }
    if idx == 62 { return "x-xss-protection"; }
    if idx >= 63 && idx <= 71 { return ":status"; }
    if idx == 72 { return "accept-language"; }
    if idx == 73 || idx == 74 { return "access-control-allow-credentials"; }
    if idx == 75 { return "access-control-allow-headers"; }
    if idx >= 76 && idx <= 78 { return "access-control-allow-methods"; }
    if idx == 79 { return "access-control-expose-headers"; }
    if idx == 80 { return "access-control-request-headers"; }
    if idx == 81 { return "access-control-request-method"; }
    if idx == 82 { return "alt-svc"; }
    if idx == 83 { return "authorization"; }
    if idx == 84 { return "content-security-policy"; }
    if idx == 85 { return "early-data"; }
    if idx == 86 { return "expect-ct"; }
    if idx == 87 { return "forwarded"; }
    if idx == 88 { return "if-range"; }
    if idx == 89 { return "origin"; }
    if idx == 90 { return "purpose"; }
    if idx == 91 { return "server"; }
    if idx == 92 { return "timing-allow-origin"; }
    if idx == 93 { return "upgrade-insecure-requests"; }
    if idx == 94 { return "user-agent"; }
    if idx == 95 { return "x-forwarded-for"; }
    if idx == 96 || idx == 97 { return "x-frame-options"; }
    if idx == 98 { return "x-frame-options"; }
    return "";
}

fn qpack_static_value(idx: int) -> str {
    if idx == 1 { return "/"; }
    if idx == 2 { return "0"; }
    if idx == 4 { return "0"; }
    if idx == 15 { return "CONNECT"; }
    if idx == 16 { return "DELETE"; }
    if idx == 17 { return "GET"; }
    if idx == 18 { return "HEAD"; }
    if idx == 19 { return "OPTIONS"; }
    if idx == 20 { return "POST"; }
    if idx == 21 { return "PUT"; }
    if idx == 22 { return "http"; }
    if idx == 23 { return "https"; }
    if idx == 24 { return "103"; }
    if idx == 25 { return "200"; }
    if idx == 26 { return "304"; }
    if idx == 27 { return "404"; }
    if idx == 28 { return "503"; }
    if idx == 29 { return "*/*"; }
    if idx == 30 { return "application/dns-message"; }
    if idx == 31 { return "gzip, deflate, br"; }
    if idx == 32 { return "gzip, deflate, br"; }
    if idx == 33 { return "bytes"; }
    if idx == 34 { return "cache-control"; }
    if idx == 35 { return "*"; }
    if idx == 36 { return "max-age=0"; }
    if idx == 37 { return "max-age=2592000"; }
    if idx == 38 { return "max-age=604800"; }
    if idx == 39 { return "no-cache"; }
    if idx == 40 { return "no-store"; }
    if idx == 41 { return "public, max-age=31536000"; }
    if idx == 42 { return "br"; }
    if idx == 43 { return "gzip"; }
    if idx == 44 { return "application/dns-message"; }
    if idx == 45 { return "application/javascript"; }
    if idx == 46 { return "application/json"; }
    if idx == 47 { return "application/x-www-form-urlencoded"; }
    if idx == 48 { return "image/gif"; }
    if idx == 49 { return "image/jpeg"; }
    if idx == 50 { return "image/png"; }
    if idx == 51 { return "text/css"; }
    if idx == 52 { return "text/html; charset=utf-8"; }
    if idx == 53 { return "text/plain"; }
    if idx == 54 { return "text/plain;charset=utf-8"; }
    if idx == 55 { return "bytes=0-"; }
    if idx == 56 { return "max-age=31536000"; }
    if idx == 57 { return "max-age=31536000; includesubdomains"; }
    if idx == 58 { return "max-age=31536000; includesubdomains; preload"; }
    if idx == 59 { return "accept-encoding"; }
    if idx == 60 { return "origin"; }
    if idx == 61 { return "nosniff"; }
    if idx == 62 { return "1; mode=block"; }
    if idx == 63 { return "100"; }
    if idx == 64 { return "204"; }
    if idx == 65 { return "206"; }
    if idx == 66 { return "302"; }
    if idx == 67 { return "400"; }
    if idx == 68 { return "403"; }
    if idx == 69 { return "421"; }
    if idx == 70 { return "425"; }
    if idx == 71 { return "500"; }
    if idx == 73 { return "FALSE"; }
    if idx == 74 { return "TRUE"; }
    if idx == 75 { return "*"; }
    if idx == 76 { return "get"; }
    if idx == 77 { return "get, post, options"; }
    if idx == 78 { return "options"; }
    if idx == 79 { return "content-length"; }
    if idx == 80 { return "content-type"; }
    if idx == 81 { return "get"; }
    if idx == 82 { return "clear"; }
    if idx == 84 { return "script-src 'none'; object-src 'none'; base-uri 'none'"; }
    if idx == 85 { return "1"; }
    if idx == 90 { return "prefetch"; }
    if idx == 92 { return "*"; }
    if idx == 93 { return "1"; }
    if idx == 97 { return "deny"; }
    if idx == 98 { return "sameorigin"; }
    return "";
}

fn qpack_find_exact(name: str, value: str) -> int {
    for i in 0..99 {
        if qpack_static_name(i) == name && qpack_static_value(i) == value {
            return i;
        }
    }
    return -1;
}

fn qpack_find_name(name: str) -> int {
    for i in 0..99 {
        if qpack_static_name(i) == name {
            return i;
        }
    }
    return -1;
}

fn qpack_encode_prefixed_int(first_mask: int, prefix_bits: int, val: int) -> bytes {
    let max_prefix = (1 << prefix_bits) - 1;
    if val < max_prefix {
        let out = b"\x00";
        out[0] = first_mask | val;
        return out;
    }
    let out = b"\x00";
    out[0] = first_mask | max_prefix;
    let rem = val - max_prefix;
    while rem >= 128 {
        let b = b"\x00";
        b[0] = (rem & 0x7f) | 0x80;
        out = out + b;
        rem = rem >> 7;
    }
    let last = b"\x00";
    last[0] = rem;
    return out + last;
}

fn qpack_decode_prefixed_int(b: bytes, off: int, prefix_bits: int) -> result[VarintRes, str] {
    if off >= len(b) {
        return err("qpack: unexpected EOF in integer");
    }
    let max_prefix = (1 << prefix_bits) - 1;
    let val = (b[off] as int) & max_prefix;
    let pos = off + 1;
    if val < max_prefix {
        return ok(VarintRes { value: val, next: pos });
    }
    let shift = 0;
    while true {
        if pos >= len(b) {
            return err("qpack: truncated integer");
        }
        if shift > 49 {
            return err("qpack: integer overflow");
        }
        let octet = b[pos] as int;
        pos = pos + 1;
        val = val + ((octet & 0x7f) << shift);
        if (octet & 0x80) == 0 {
            break;
        }
        shift = shift + 7;
    }
    return ok(VarintRes { value: val, next: pos });
}

gc struct StrRes {
    value: str,
    next: int,
}

fn qpack_decode_str(huff: http2.Huff, b: bytes, off: int, prefix_bits: int, h_bit_mask: int) -> result[StrRes, str] {
    if off >= len(b) {
        return err("qpack: unexpected EOF in string");
    }
    let is_huff = ((b[off] as int) & h_bit_mask) != 0;
    let lr = qpack_decode_prefixed_int(b, off, prefix_bits);
    guard let l = lr else |e| { return err(e); }
    let end = l.next + l.value;
    if end > len(b) {
        return err("qpack: truncated string");
    }
    let raw = b[l.next..end];
    if is_huff {
        let dr = http2.huff_decode(huff, raw);
        guard let dec = dr else |e| { return err("qpack huffman: " + e); }
        return ok(StrRes { value: to_str(dec), next: end });
    }
    return ok(StrRes { value: to_str(raw), next: end });
}

pub fn qpack_encode(headers: [Header]) -> bytes {
    // Field Section Prefix: Required Insert Count = 0, Sign=0, Delta Base = 0.
    let out = b"\x00\x00";
    for h in headers {
        let exact = qpack_find_exact(h.name, h.value);
        if exact >= 0 {
            // Indexed Field Line: 1 T=1 Index(6+)
            out = out + qpack_encode_prefixed_int(0xc0, 6, exact);
        } else {
            let nidx = qpack_find_name(h.name);
            let vb = to_bytes(h.value);
            if nidx >= 0 {
                // Literal Field Line With Name Reference: 01 N=0 T=1 Index(4+)
                out = out + qpack_encode_prefixed_int(0x50, 4, nidx);
                out = out + qpack_encode_prefixed_int(0x00, 7, len(vb)) + vb;
            } else {
                // Literal Field Line With Literal Name: 001 N=0 H=0 NameLen(3+)
                let nb = to_bytes(h.name);
                out = out + qpack_encode_prefixed_int(0x20, 3, len(nb)) + nb;
                out = out + qpack_encode_prefixed_int(0x00, 7, len(vb)) + vb;
            }
        }
    }
    return out;
}

pub fn qpack_decode(block: bytes, max_headers: int) -> result[[Header], str] {
    if len(block) < 2 {
        return err("qpack: field section shorter than prefix");
    }
    let ric_r = qpack_decode_prefixed_int(block, 0, 8);
    guard let ric = ric_r else |e| { return err(e); }
    if ric.value != 0 {
        return err("qpack: non-zero Required Insert Count unsupported");
    }
    let db_r = qpack_decode_prefixed_int(block, ric.next, 7);
    guard let db = db_r else |e| { return err(e); }

    let huff = http2.huff_new();
    let out: [Header] = [];
    let pos = db.next;
    while pos < len(block) {
        if len(out) >= max_headers {
            return err("qpack: header field count exceeds limit");
        }
        let b0 = block[pos] as int;
        if (b0 & 0x80) != 0 {
            // Indexed Field Line: 1 T Index(6+)
            let is_static = (b0 & 0x40) != 0;
            if !is_static {
                return err("qpack: dynamic table indexed field unsupported");
            }
            let ir = qpack_decode_prefixed_int(block, pos, 6);
            guard let idx = ir else |e| { return err(e); }
            if idx.value < 0 || idx.value >= 99 {
                return err("qpack: static index out of range");
            }
            push(out, Header {
                name: qpack_static_name(idx.value),
                value: qpack_static_value(idx.value),
            });
            pos = idx.next;
        } else if (b0 & 0xc0) == 0x40 {
            // Literal Field Line With Name Reference: 01 N T Index(4+)
            let is_static = (b0 & 0x10) != 0;
            if !is_static {
                return err("qpack: dynamic table name ref unsupported");
            }
            let ir = qpack_decode_prefixed_int(block, pos, 4);
            guard let idx = ir else |e| { return err(e); }
            if idx.value < 0 || idx.value >= 99 {
                return err("qpack: static name ref out of range");
            }
            let vr = qpack_decode_str(huff, block, idx.next, 7, 0x80);
            guard let v = vr else |e| { return err(e); }
            push(out, Header { name: qpack_static_name(idx.value), value: v.value });
            pos = v.next;
        } else if (b0 & 0xe0) == 0x20 {
            // Literal Field Line With Literal Name: 001 N H NameLen(3+)
            let nr = qpack_decode_str(huff, block, pos, 3, 0x08);
            guard let n = nr else |e| { return err(e); }
            let vr = qpack_decode_str(huff, block, n.next, 7, 0x80);
            guard let v = vr else |e| { return err(e); }
            push(out, Header { name: n.value, value: v.value });
            pos = v.next;
        } else {
            return err("qpack: unsupported post-base field representation");
        }
    }
    return ok(out);
}
