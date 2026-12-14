// HTTP Content-Encoding negotiation (RFC 9110) and response compression
// supporting zstd, br (brotli), and gzip.

import "compress";
import "strings";

// Parse an optional ";q=..." weight from an Accept-Encoding item, returning
// 0..1000 (default 1000 when omitted, 0 when explicitly rejected with q=0).
fn parse_qvalue(item: str) -> int {
    let semi = strings.find(item, ";");
    if semi < 0 { return 1000; }
    let rest = strings.slice(item, semi + 1, len(item));
    for part in strings.split(rest, ";") {
        let t = strings.to_lower(strings.trim(part));
        if strings.has_prefix(t, "q=") {
            let v = strings.trim(strings.slice(t, 2, len(t)));
            if v == "0" || v == "0.0" || v == "0.00" || v == "0.000" {
                return 0;
            }
            if v == "1" || v == "1.0" || v == "1.00" || v == "1.000" {
                return 1000;
            }
            if strings.has_prefix(v, "0.") {
                let frac = strings.slice(v, 2, len(v));
                if len(frac) == 1 { return (to_int(frac) ?? 0) * 100; }
                if len(frac) == 2 { return (to_int(frac) ?? 0) * 10; }
                if len(frac) >= 3 { return to_int(strings.slice(frac, 0, 3)) ?? 0; }
            }
            return 0;
        }
    }
    return 1000;
}

fn item_coding(item: str) -> str {
    let semi = strings.find(item, ";");
    let raw = item;
    if semi >= 0 { raw = strings.slice(item, 0, semi); }
    return strings.to_lower(strings.trim(raw));
}

// Pick the best supported encoding ("zstd", "br", or "gzip") for a client's
// Accept-Encoding header per RFC 9110 q-values. Among equally weighted
// encodings, prefers zstd > br > gzip. Returns "" when none is acceptable.
pub fn negotiate_encoding(accept_encoding: str) -> str {
    if len(strings.trim(accept_encoding)) == 0 {
        return "";
    }
    let q_zstd = -1;
    let q_br = -1;
    let q_gzip = -1;
    let q_star = -1;

    for raw in strings.split(accept_encoding, ",") {
        let coding = item_coding(raw);
        if len(coding) == 0 { continue; }
        let q = parse_qvalue(raw);
        if coding == "zstd" {
            q_zstd = q;
        } else if coding == "br" {
            q_br = q;
        } else if coding == "gzip" || coding == "x-gzip" {
            q_gzip = q;
        } else if coding == "*" {
            q_star = q;
        }
    }

    if q_zstd < 0 && q_star >= 0 { q_zstd = q_star; }
    if q_br < 0 && q_star >= 0 { q_br = q_star; }
    if q_gzip < 0 && q_star >= 0 { q_gzip = q_star; }

    let best = "";
    let best_q = 0;
    if q_zstd > best_q { best = "zstd"; best_q = q_zstd; }
    if q_br > best_q { best = "br"; best_q = q_br; }
    if q_gzip > best_q { best = "gzip"; best_q = q_gzip; }
    return best;
}

fn has_extra_header(extra: [str], lname: str) -> bool {
    for h in extra {
        let colon = strings.find(h, ":");
        if colon > 0 {
            let name = strings.to_lower(strings.trim(strings.slice(h, 0, colon)));
            if name == lname { return true; }
        }
    }
    return false;
}

// Compress `resp.body` according to `req`'s Accept-Encoding header using zstd,
// br, or gzip. Skips empty/small bodies (< 256 bytes), 204/304 responses, and
// responses that already set Content-Encoding. Adds Content-Encoding and Vary.
pub fn compress_response(req: Request, resp: Response) -> Response {
    if resp.status == 204 || resp.status == 304 || len(resp.body) < 256 {
        return resp;
    }
    if has_extra_header(resp.extra, "content-encoding") {
        return resp;
    }
    let ae = header_or(req, "accept-encoding", "");
    let enc = negotiate_encoding(ae);
    if len(enc) == 0 {
        return resp;
    }
    let encoded = b"";
    if enc == "zstd" {
        guard let b = compress.zstd(resp.body) else { return resp; }
        encoded = b;
    } else if enc == "br" {
        guard let b = compress.brotli(resp.body) else { return resp; }
        encoded = b;
    } else if enc == "gzip" {
        guard let b = compress.gzip(resp.body) else { return resp; }
        encoded = b;
    } else {
        return resp;
    }
    if len(encoded) >= len(resp.body) {
        return resp;
    }
    let extra: [str] = [];
    for h in resp.extra { push(extra, h); }
    push(extra, "Content-Encoding: " + enc);
    if !has_extra_header(extra, "vary") {
        push(extra, "Vary: Accept-Encoding");
    }
    return Response {
        status: resp.status,
        status_text: resp.status_text,
        content_type: resp.content_type,
        location: resp.location,
        extra: extra,
        body: encoded,
    };
}
