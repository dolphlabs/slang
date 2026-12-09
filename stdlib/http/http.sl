import "builder";
import "byteutil";
import "strings";
import "time";

// `raw_headers` is exactly the CRLF-separated "name: value" lines this
// request's header block was made of, unparsed -- not a map[str]str.
// Building a map costs an allocation for the map plus roughly two more
// per header, on every request, whether or not anything ever reads a
// header; most requests never do. `header`/`header_or` scan this
// directly (strings.find_field, no allocation for the search itself);
// `headers()` builds a map from it on demand for a caller that
// genuinely wants one. Constructed only by `parse`/`read` (off the
// wire) or `request` (validated, from a map) -- never assign this field
// directly from unvalidated bytes; a value containing "\r\n" inside a
// hand-built block is a second header no map ever held.
pub gc struct Request {
    method: str,
    path: str,
    version: str,
    raw_headers: bytes,
    body: bytes,
}

// `read` couples two things that only sometimes belong together:
// filling the caller's buffer and framing what's in it. serve_conn
// needs the split for frame dispatch: read_frame frames with the
// same scans/errors/rules as read, but returns the parsed head
// (method/path strs, header block, body) instead of a Request --
// so the router matches on strs with no raw copy, no rescan, no
// second slice. Offsets stay for Frame callers and tests; the
// serve path does not use them.
pub gc struct WireFrame {
    line_end: int,
    head_end: int,
    body_start: int,
    body_end: int,
    end: int,
    version: int,
    close: bool,
    filled: int,
    method: str,
    path: str,
    headers: bytes,
    body: bytes,
}

pub gc struct Incoming {
    req: Request,
    filled: int,
}

// The request WITHOUT materialising method/path/version strs: framing
// offsets only. `read`/`serve` use this when they only route on the
// raw path bytes (see path_matches below); `parse` keeps returning
// strs for callers that actually need them.
pub gc struct Frame {
    line_end: int,
    head_end: int,
    body_start: int,
    body_end: int,
    version: int,
    has_decoded: bool,
    decoded: bytes,
}

pub gc struct Response {
    status: i32,
    status_text: str,
    content_type: str,
    location: str,
    extra: [str],
    body: bytes,
}

fn lower_byte(b: int) -> int {
    if b >= 65 && b <= 90 {
        return b + 32;
    }
    return b;
}

fn lower_ascii(s: str) -> str {
    let b = to_bytes(s);
    let i = 0;
    while i < len(b) {
        b[i] = lower_byte(b[i]);
        i = i + 1;
    }
    return to_str(b);
}

// A header name, lowercased, in one allocation straight off the wire.
//
// This was `lower_ascii(to_str(raw[lo..hi]))`: a slice, a str, the bytes
// lower_ascii copied it back into, and the str it returned -- four
// allocations and three passes over the same few characters, per header,
// per request. `strings.from_bytes_lower` cut that to one; the wire
// form below keeps the one allocation but skips the bytes copy too,
// since the head already sits in the caller's arena buffer.
fn header_name(raw: bytes, lo: int, hi: int) -> str {
    return strings.from_bytes_lower(raw, lo, hi);
}

fn header_name_wire(raw: wire, lo: int, hi: int) -> str {
    return strings.from_wire_lower(raw, lo, hi);
}

fn is_ows(b: int) -> bool {
    return b == 32 || b == 9;
}

fn find_crlf_wire(b: wire, from: int) -> int {
    let n = len(b);
    let i = from;
    while i + 1 < n {
        if b[i] == 13 && b[i + 1] == 10 {
            return i;
        }
        i = i + 1;
    }
    return -1;
}

// Bounded twin: searches only `buf[from..n]`, for walkers over bytes
// that have arrived but a wire that is larger. Unbounded find_crlf_wire
// above is for the head scan, where `filled == n` already.
fn find_crlf_wire_n(buf: wire, from: int, n: int) -> int {
    if n > len(buf) {
        n = len(buf);
    }
    let i = from;
    while i + 1 < n {
        if buf[i] == 13 && buf[i + 1] == 10 {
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

fn find_blank_line(b: bytes) -> int {
    let i = 0;
    let n = len(b);
    while i + 3 < n {
        if b[i] == 13 && b[i + 1] == 10 && b[i + 2] == 13 && b[i + 3] == 10 {
            return i;
        }
        i = i + 1;
    }
    return -1;
}

// Same scan as find_blank_line, directly on the socket buffer: read()'s
// only use of copy_wire used to be so it had bytes to search, which
// meant copying the body along with the head just to find where the
// head ends. `n` is `filled`, not `len(w)` -- the buffer usually has
// unread capacity past what's actually arrived, and this must not match
// inside it.
fn find_blank_line_wire(w: wire, n: int) -> int {
    if n > len(w) {
        n = len(w);
    }
    let i = 0;
    while i + 3 < n {
        if w[i] == 13 && w[i + 1] == 10 && w[i + 2] == 13 && w[i + 3] == 10 {
            return i;
        }
        i = i + 1;
    }
    return -1;
}

// Digits only, and at most 18 of them. Unbounded, `n * 10 + d` wrapped:
// "Content-Length: 18446744073709551619" (2^64 + 3) framed as 3 bytes, and
// the rest of the body was read as the NEXT request -- a request-smuggling
// primitive against any proxy that computes the length correctly. 18
// digits cannot overflow a 64-bit int, and no real body is an exabyte.
//
// Takes the range directly rather than a str: the only caller has a
// Content-Length value sitting in the request's own bytes already, and
// to_bytes(str) to get back to bytes just to read digits off it was a
// copy this never needed to make.
fn parse_digits(raw: bytes, lo: int, hi: int) -> result[int, str] {
    if hi <= lo {
        return err("empty number");
    }
    if hi - lo > 18 {
        return err("number too large");
    }
    let n = 0;
    let i = lo;
    while i < hi {
        let d = raw[i];
        if d < 48 || d > 57 {
            return err("bad number");
        }
        n = n * 10 + (d - 48);
        i = i + 1;
    }
    return ok(n);
}

fn parse_digits_wire(raw: wire, lo: int, hi: int) -> result[int, str] {
    if hi <= lo {
        return err("empty number");
    }
    let v = 0;
    let i = lo;
    while i < hi {
        let d = raw[i] - 48;
        if d < 0 || d > 9 {
            return err("bad digit");
        }
        v = v * 10 + d;
        i = i + 1;
    }
    return ok(v);
}

fn trim_ows(b: bytes) -> bytes {
    let lo = 0;
    let hi = len(b);
    while lo < hi && is_ows(b[lo]) {
        lo = lo + 1;
    }
    while hi > lo && is_ows(b[hi - 1]) {
        hi = hi - 1;
    }
    return b[lo..hi];
}

fn copy_wire(w: wire, n: int) -> bytes {
    // One copy. This was `out = out + one_byte` for every byte, run on every
    // recv: quadratic in the request size, and so a denial of service -- a
    // single 200KB POST cost about fifteen seconds of CPU.
    return to_bytes(w[0..n]);
}

fn recv_fault(deadline: until) -> fault {
    if until_hit(deadline) {
        return fault_timeout();
    }
    return fault_io();
}

// What one pass over a header block needs to hand back to build both a
// Request (raw_headers, unparsed) and answer frame()'s questions
// (Content-Length / Transfer-Encoding verdicts, plus the connection
// close verdict) without extracting anything as a string unless a
// later stage actually needs it -- most GETs have none of the three
// on the hot path, and a POST has one, not all.
gc struct HeaderScan {
    raw_headers: bytes,
    has_content_length: bool,
    cl_lo: int,
    cl_hi: int,
    has_transfer_encoding: bool,
    te_is_chunked: bool,
    // Connection verdict, recorded during the same single pass:
    // 0 = absent, 1 = "close", 2 = "keep-alive", 3 = other. In-place
    // byte compares, no value str -- wants_close_head used to cost
    // a find_field slice + a value_at copy per request; now it is
    // two field reads.
    conn: int,
    end: int,
}

// Zero-allocation case-insensitive compares against the handful of fixed
// literals the parser itself cares about (as opposed to `header_name`,
// which lowercases and allocates ANY header name a caller might later
// ask `header()` for by an arbitrary str -- see its own comment). These
// three are the entire fixed set scan_headers and frame() ever compare
// against, so hand-writing each as a length check plus a chain of byte
// compares costs nothing per call and, unlike header_name, nothing per
// header line scanned either. Generated from the literal's own ASCII
// codes rather than typed by hand, to keep a single mistyped digit out
// of code that decides where a request's body starts.
fn value_is_chunked(raw: bytes, lo: int, hi: int) -> bool {
    if hi - lo != 7 {
        return false;
    }
    return lower_byte(raw[lo]) == 99 && lower_byte(raw[lo + 1]) == 104 &&
           lower_byte(raw[lo + 2]) == 117 && lower_byte(raw[lo + 3]) == 110 &&
           lower_byte(raw[lo + 4]) == 107 && lower_byte(raw[lo + 5]) == 101 &&
           lower_byte(raw[lo + 6]) == 100;
}

fn is_content_length_wire(raw: wire, lo: int, hi: int) -> bool {
    if hi - lo != 14 {
        return false;
    }
    return lower_byte(raw[lo + 0]) == 99 &&
           lower_byte(raw[lo + 1]) == 111 &&
           lower_byte(raw[lo + 2]) == 110 &&
           lower_byte(raw[lo + 3]) == 116 &&
           lower_byte(raw[lo + 4]) == 101 &&
           lower_byte(raw[lo + 5]) == 110 &&
           lower_byte(raw[lo + 6]) == 116 &&
           lower_byte(raw[lo + 7]) == 45 &&
           lower_byte(raw[lo + 8]) == 108 &&
           lower_byte(raw[lo + 9]) == 101 &&
           lower_byte(raw[lo + 10]) == 110 &&
           lower_byte(raw[lo + 11]) == 103 &&
           lower_byte(raw[lo + 12]) == 116 &&
           lower_byte(raw[lo + 13]) == 104;
}

fn is_transfer_encoding_wire(raw: wire, lo: int, hi: int) -> bool {
    if hi - lo != 17 {
        return false;
    }
    return lower_byte(raw[lo + 0]) == 116 &&
           lower_byte(raw[lo + 1]) == 114 &&
           lower_byte(raw[lo + 2]) == 97 &&
           lower_byte(raw[lo + 3]) == 110 &&
           lower_byte(raw[lo + 4]) == 115 &&
           lower_byte(raw[lo + 5]) == 102 &&
           lower_byte(raw[lo + 6]) == 101 &&
           lower_byte(raw[lo + 7]) == 114 &&
           lower_byte(raw[lo + 8]) == 45 &&
           lower_byte(raw[lo + 9]) == 101 &&
           lower_byte(raw[lo + 10]) == 110 &&
           lower_byte(raw[lo + 11]) == 99 &&
           lower_byte(raw[lo + 12]) == 111 &&
           lower_byte(raw[lo + 13]) == 100 &&
           lower_byte(raw[lo + 14]) == 105 &&
           lower_byte(raw[lo + 15]) == 110 &&
           lower_byte(raw[lo + 16]) == 103;
}

// Same, directly on the socket buffer: `read` already framed the
// value there and only needs the match, not a `str` for it.
fn value_is_chunked_wire(raw: wire, lo: int, hi: int) -> bool {
    let i = lo;
    while i < hi {
        while i < hi && (raw[i] == 32 || raw[i] == 9 || raw[i] == 44) {
            i = i + 1;
        }
        let s = i;
        while i < hi && raw[i] != 32 && raw[i] != 9 && raw[i] != 44 {
            i = i + 1;
        }
        if i - s == 7 {
            if lower_byte(raw[s]) == 99 && lower_byte(raw[s + 1]) == 104
                && lower_byte(raw[s + 2]) == 117 && lower_byte(raw[s + 3]) == 110
                && lower_byte(raw[s + 4]) == 107 && lower_byte(raw[s + 5]) == 101
                && lower_byte(raw[s + 6]) == 100 {
                return true;
            }
        }
    }
    return false;
}

fn value_at_wire(raw: wire, at: int) -> str {
    let end = find_crlf_wire(raw, at);
    if end < 0 {
        end = len(raw);
    }
    return strings.from_wire(raw, at, end);
}

// "connection" is 10 bytes: c-o-n-n-e-c-t-i-o-n. Length check plus
// inline lowercased compares, same hand-written shape as the CL/TE
// matchers above -- the scan already walks every header name, so
// matching this one costs nothing extra per line.
fn is_connection_wire(raw: wire, lo: int, hi: int) -> bool {
    if hi - lo != 10 {
        return false;
    }
    return lower_byte(raw[lo + 0]) == 99 &&
           lower_byte(raw[lo + 1]) == 111 &&
           lower_byte(raw[lo + 2]) == 110 &&
           lower_byte(raw[lo + 3]) == 110 &&
           lower_byte(raw[lo + 4]) == 101 &&
           lower_byte(raw[lo + 5]) == 99 &&
           lower_byte(raw[lo + 6]) == 116 &&
           lower_byte(raw[lo + 7]) == 105 &&
           lower_byte(raw[lo + 8]) == 111 &&
           lower_byte(raw[lo + 9]) == 110;
}

// The connection VALUE verdict, in place: 1 = "close", 2 =
// "keep-alive", 3 = anything else. OWS already trimmed (vlo/vhi),
// case-insensitive, no allocation -- the only values the close
// decision branches on.
fn conn_value_wire(raw: wire, vlo: int, vhi: int) -> int {
    let n = vhi - vlo;
    if n == 5 {
        if lower_byte(raw[vlo]) == 99 && lower_byte(raw[vlo + 1]) == 108 &&
           lower_byte(raw[vlo + 2]) == 111 && lower_byte(raw[vlo + 3]) == 115 &&
           lower_byte(raw[vlo + 4]) == 101 {
            return 1;
        }
        return 3;
    }
    if n == 10 {
        if lower_byte(raw[vlo]) == 107 && lower_byte(raw[vlo + 1]) == 101 &&
           lower_byte(raw[vlo + 2]) == 101 && lower_byte(raw[vlo + 3]) == 112 &&
           lower_byte(raw[vlo + 4]) == 45 && lower_byte(raw[vlo + 5]) == 97 &&
           lower_byte(raw[vlo + 6]) == 108 && lower_byte(raw[vlo + 7]) == 105 &&
           lower_byte(raw[vlo + 8]) == 118 && lower_byte(raw[vlo + 9]) == 101 {
            return 2;
        }
        return 3;
    }
    return 3;
}

// HeaderScan's pass over the socket buffer, its verdicts written into
// `hd` (see WireHead) rather than returned as a HeaderScan inside a
// result: "" when the block scanned clean, else the error.
fn scan_headers_wire(raw: wire, start: int, sep: int, hd: WireHead) -> str {
    let i = start;
    let has_cl = false;
    let cl_lo = 0;
    let cl_hi = 0;
    let has_te = false;
    let te_chunked = false;
    let conn = 0;
    while i < sep {
        let eol = find_crlf_wire(raw, i);
        if eol < 0 || eol > sep {
            return "malformed header";
        }
        if eol == i {
            break;
        }
        if is_ows(raw[i]) {
            return "folded header";
        }
        let colon = byteutil.find_wire(raw, i, 58);
        if colon < 0 || colon >= eol || colon == i {
            return "malformed header";
        }
        let vlo = colon + 1;
        let vhi = eol;
        while vlo < vhi && is_ows(raw[vlo]) {
            vlo = vlo + 1;
        }
        while vhi > vlo && is_ows(raw[vhi - 1]) {
            vhi = vhi - 1;
        }
        if is_content_length_wire(raw, i, colon) {
            if has_cl {
                return "repeated content-length header";
            }
            has_cl = true;
            cl_lo = vlo;
            cl_hi = vhi;
        } else if is_transfer_encoding_wire(raw, i, colon) {
            if has_te {
                return "repeated transfer-encoding header";
            }
            has_te = true;
            te_chunked = value_is_chunked_wire(raw, vlo, vhi);
        } else if is_connection_wire(raw, i, colon) {
            // Last one wins, same as header() -- a repeated
            // Connection is not a framing error, just unusual.
            conn = conn_value_wire(raw, vlo, vhi);
        }
        i = eol + 2;
    }
    hd.has_content_length = has_cl;
    hd.cl_lo = cl_lo;
    hd.cl_hi = cl_hi;
    hd.has_transfer_encoding = has_te;
    hd.te_is_chunked = te_chunked;
    hd.conn = conn;
    hd.headers_end = i;
    return "";
}

fn is_content_length(raw: bytes, lo: int, hi: int) -> bool {
    if hi - lo != 14 {
        return false;
    }
    return lower_byte(raw[lo + 0]) == 99 &&
           lower_byte(raw[lo + 1]) == 111 &&
           lower_byte(raw[lo + 2]) == 110 &&
           lower_byte(raw[lo + 3]) == 116 &&
           lower_byte(raw[lo + 4]) == 101 &&
           lower_byte(raw[lo + 5]) == 110 &&
           lower_byte(raw[lo + 6]) == 116 &&
           lower_byte(raw[lo + 7]) == 45 &&
           lower_byte(raw[lo + 8]) == 108 &&
           lower_byte(raw[lo + 9]) == 101 &&
           lower_byte(raw[lo + 10]) == 110 &&
           lower_byte(raw[lo + 11]) == 103 &&
           lower_byte(raw[lo + 12]) == 116 &&
           lower_byte(raw[lo + 13]) == 104;
}

fn is_transfer_encoding(raw: bytes, lo: int, hi: int) -> bool {
    if hi - lo != 17 {
        return false;
    }
    return lower_byte(raw[lo + 0]) == 116 &&
           lower_byte(raw[lo + 1]) == 114 &&
           lower_byte(raw[lo + 2]) == 97 &&
           lower_byte(raw[lo + 3]) == 110 &&
           lower_byte(raw[lo + 4]) == 115 &&
           lower_byte(raw[lo + 5]) == 102 &&
           lower_byte(raw[lo + 6]) == 101 &&
           lower_byte(raw[lo + 7]) == 114 &&
           lower_byte(raw[lo + 8]) == 45 &&
           lower_byte(raw[lo + 9]) == 101 &&
           lower_byte(raw[lo + 10]) == 110 &&
           lower_byte(raw[lo + 11]) == 99 &&
           lower_byte(raw[lo + 12]) == 111 &&
           lower_byte(raw[lo + 13]) == 100 &&
           lower_byte(raw[lo + 14]) == 105 &&
           lower_byte(raw[lo + 15]) == 110 &&
           lower_byte(raw[lo + 16]) == 103;
}

// One pass, same structural rules parse_headers always enforced (folded
// header, no colon, missing terminator, a repeated Content-Length or
// Transfer-Encoding) -- this removes the allocations that rule enforced
// them, not the rule. `header_name` still costs one allocation per line
// (it's how every line's name is compared against the two names that
// matter here), which is the one allocation scan_headers spends; nothing
// beyond it is extracted unless it's the CL/TE value, and even those are
// offsets, never a string, here.
// `parse_frame`'s own copy: same framing numbers as fold_line, but
// the name/value arrive as offsets so no strs are built. Carries
// cl/te/close as three ints in the caller: clen (or -1), te (0/1),
// close (0/1). Returns 0 on success.
fn fold_framing_line(raw: bytes, nlo: int, nhi: int, vlo: int, vhi: int,
                     clen: int, te: int) -> result[int, str] {
    if match_token_range(raw, nlo, nhi, "content-length") {
        let n = parse_digits(raw, vlo, vhi);
        guard let v = n else let e = err_of(n) {
            return err(e);
        }
        if te == 1 {
            return err("both Content-Length and Transfer-Encoding");
        }
        if clen >= 0 {
            return err("repeated Content-Length");
        }
        return ok(v);
    }
    if match_token_range(raw, nlo, nhi, "transfer-encoding") {
        if clen >= 0 {
            return err("both Content-Length and Transfer-Encoding");
        }
        if te == 1 {
            return err("repeated Transfer-Encoding");
        }
        let t = trim_range(raw, vlo, vhi);
        if t != "chunked" {
            return err("unsupported Transfer-Encoding");
        }
        return ok(-2);
    }
    return ok(-3);
}

fn framing_close_line(raw: bytes, nlo: int, nhi: int, vlo: int,
                      vhi: int) -> bool {
    if !match_token_range(raw, nlo, nhi, "connection") {
        return false;
    }
    return trim_range(raw, vlo, vhi) == "close";
}

// Framing check WITHOUT scan_headers' one allocation: walks the same
// line shape (name ':' value with no bare CR/LF) but keeps only the
// CL/TE verdict -- no offsets, no raw_headers slice. parse_frame uses
// this; scan_headers stays for parse() and the header readers, which
// need the offsets.
// Compare raw[nlo..nhi] against a lowercase token without building a
// str: length check, then byte compare with ASCII folding.
fn match_token_range(raw: bytes, nlo: int, nhi: int, tok: str) -> bool {
    let tb = to_bytes(tok);
    if nhi - nlo != len(tb) {
        return false;
    }
    let i = 0;
    while i < len(tb) {
        if lower_byte(raw[nlo + i]) != tb[i] {
            return false;
        }
        i = i + 1;
    }
    return true;
}

// Trim OWS off raw[lo..hi] as a str: the ONE allocation framing_ok
// still spends, and only on a TE/connection line (rare). CL digits
// never pass through here -- parse_digits reads them in place.
fn trim_range(raw: bytes, lo: int, hi: int) -> str {
    let vlo = lo;
    let vhi = hi;
    while vlo < vhi && is_ows(raw[vlo]) {
        vlo = vlo + 1;
    }
    while vhi > vlo && is_ows(raw[vhi - 1]) {
        vhi = vhi - 1;
    }
    return strings.from_bytes_lower(raw, vlo, vhi);
}

fn framing_ok(raw: bytes, start: int, sep: int) -> result[HeaderScan, str] {
    // parse_frame's verdicts live in two ints, not a struct: clen (or
    // -1), te (0/1). The hot loop owns zero GC.
    let clen = -1;
    let te = 0;
    let i = start;
    while i < sep {
        let eol = find_crlf(raw, i);
        if eol < 0 || eol > sep {
            return err("malformed header line");
        }
        if eol == i {
            return err("malformed header line");
        }
        let c = i;
        while c < eol && raw[c] != 58 {
            if raw[c] == 13 || raw[c] == 10 {
                return err("malformed header line");
            }
            c = c + 1;
        }
        if c >= eol {
            return err("header without colon");
        }
        if c == i {
            return err("empty header name");
        }
        let v = c + 1;
        while v < eol && is_ows(raw[v]) {
            v = v + 1;
        }
        let frr = fold_framing_line(raw, i, c, v, eol, clen, te);
        guard let code = frr else let e = err_of(frr) {
            return err(e);
        }
        if code >= 0 {
            clen = code;
        } else if code == -2 {
            te = 1;
        }
        i = eol + 2;
    }
    // Unpack into the scan result frame() expects: cl presence, TE
    // verdict, end. The CL DIGITS still need offsets for frame() to
    // parse -- rescan just that one line (rare: only when CL is
    // present) rather than recording offsets for every line.
    let hs = HeaderScan {
        raw_headers: b"", has_content_length: false, cl_lo: -1, cl_hi: -1,
        has_transfer_encoding: false, te_is_chunked: false, conn: 0, end: sep
    };
    if te == 1 {
        hs.has_transfer_encoding = true;
        hs.te_is_chunked = true;
        return ok(hs);
    }
    if clen < 0 {
        return ok(hs);
    }
    hs.has_content_length = true;
    let j = start;
    while j < sep {
        let eol = find_crlf(raw, j);
        if eol < 0 || eol > sep {
            return err("malformed header line");
        }
        let c = j;
        while c < eol && raw[c] != 58 {
            c = c + 1;
        }
        if c < eol && match_token_range(raw, j, c, "content-length") {
            let v = c + 1;
            while v < eol && is_ows(raw[v]) {
                v = v + 1;
            }
            let w = eol;
            while w > v && is_ows(raw[w - 1]) {
                w = w - 1;
            }
            hs.cl_lo = v;
            hs.cl_hi = w;
            return ok(hs);
        }
        j = eol + 2;
    }
    return ok(hs);
}


// Framing check WITHOUT scan_headers' one allocation: walks the same
// line shape (name ':' value with no bare CR/LF, first line is the
// already-validated request line) but keeps only the CL/TE verdict.
// parse_frame uses this; scan_headers stays for parse() and the
// header readers, which need the offsets.
fn scan_headers(raw: bytes, start: int, sep: int) -> result[HeaderScan, str] {
    // Walked in `raw`'s own absolute positions, not a block pre-sliced to
    // `raw[start..sep]` -- for any request with at least one header, the
    // LAST header's own terminating "\r\n" is not separate from the blank
    // line's: find_blank_line's 4-byte match sits exactly where a header
    // section ends and the blank line begins, so that "\r\n" is shared
    // between the two, and slicing at `sep` cuts it off the block
    // entirely, silently. `eol > sep` (not `>=`) is what let the ORIGINAL
    // parse_headers accept a last header line whose own eol lands
    // exactly on `sep` -- this keeps that, and the header block sliced
    // out below is exactly as much of `raw` as this loop actually
    // consumed, however that boundary fell.
    let i = start;
    let has_cl = false;
    let cl_lo = 0;
    let cl_hi = 0;
    let has_te = false;
    let te_chunked = false;
    while i < sep {
        let eol = find_crlf(raw, i);
        if eol < 0 || eol > sep {
            return err("malformed header");
        }
        if eol == i {
            break;
        }
        if is_ows(raw[i]) {
            return err("folded header");
        }
        let colon = byteutil.find(raw, i, 58);
        if colon < 0 || colon >= eol || colon == i {
            return err("malformed header");
        }
        let vlo = colon + 1;
        let vhi = eol;
        while vlo < vhi && is_ows(raw[vlo]) {
            vlo = vlo + 1;
        }
        while vhi > vlo && is_ows(raw[vhi - 1]) {
            vhi = vhi - 1;
        }
        // Compared against the two fixed names directly, not through
        // header_name(): that allocates a lowercased copy of EVERY
        // header's name to compare it against these same two literals,
        // which is the one cost scan_headers still had after the first
        // pass at this file -- most headers are neither of these two, so
        // most of that allocation bought nothing. is_content_length/
        // is_transfer_encoding compare in place instead.
        //
        // The two headers that decide where a request ENDS may not repeat.
        // Other headers still take the last value, as before; these two
        // did too, so two disagreeing Content-Lengths were accepted with
        // the last silently winning -- while a proxy honouring the first
        // framed the same bytes differently. RFC 9112 section 6.3: reject.
        // The offsets recorded here (cl_lo/cl_hi) are into `raw`, same as
        // vlo/vhi -- NOT re-based to the sliced block below, which is why
        // frame() is handed `raw` alongside the scan result rather than
        // reading through raw_headers alone.
        if is_content_length(raw, i, colon) {
            if has_cl {
                return err("repeated content-length header");
            }
            has_cl = true;
            cl_lo = vlo;
            cl_hi = vhi;
        } else if is_transfer_encoding(raw, i, colon) {
            if has_te {
                return err("repeated transfer-encoding header");
            }
            has_te = true;
            te_chunked = value_is_chunked(raw, vlo, vhi);
        }
        i = eol + 2;
    }
    // `i` is exactly as far as the loop above actually consumed: for one
    // or more headers, the position right after the last one's own
    // "\r\n" (which, per the comment at the top of this function, is
    // always sep + 2 for a well-formed section, but this reads the
    // position the loop actually reached rather than trusting a formula
    // to agree with it); for zero headers, the loop body never ran and i
    // is still `start`, giving an empty slice.
    return ok(HeaderScan {
        raw_headers: raw[start..i],
        has_content_length: has_cl, cl_lo: cl_lo, cl_hi: cl_hi,
        has_transfer_encoding: has_te, te_is_chunked: te_chunked,
        conn: 0,
        end: i
    });
}

// ---- framing: where does this request's body end? ----------------------
//
// `frame` answers it for `parse()` (bytes already in hand); `read`
// answers it for the socket path with the wire twin below. Same rules
// (folded/no-colon/terminator/repeated-CL-or-TE) in both; the recorded
// offsets are into `raw`'s own positions either way.
// but a security one: if a front proxy and this server frame a request
// differently, the leftover bytes are read as a second request the proxy
// never saw -- request smuggling.
//
// Rules (RFC 9112 section 6):
//   - Transfer-Encoding: chunked, and nothing else. Any other coding, or a
//     list of codings, is refused rather than guessed at.
//   - Transfer-Encoding AND Content-Length together: refused. RFC 9112 lets
//     a server pick Transfer-Encoding; refusing is the choice that cannot
//     disagree with anyone.
//   - Transfer-Encoding in an HTTP/1.0 request: refused (section 6.1).
//   - Otherwise Content-Length, or no body.

// Chunk-size lines (with extensions) and the trailer section have their own
// ceilings: the buffer bounds the total, but without these one oversized
// line would be waited on until the buffer filled.
let MAX_CHUNK_LINE = 1024;
let MAX_TRAILERS = 8192;

gc struct Framing {
    complete: bool,
    end: int,      // offset one past the message, when complete
    need: int,     // total size when known up front (Content-Length), else -1
    body: bytes,
    body_lo: int,  // wire twin only: body start for the caller's own copy
}

fn incomplete(need: int) -> Framing {
    return Framing { complete: false, end: 0, need: need, body: b"", body_lo: 0 };
}

fn hex_val(b: int) -> int {
    if b >= 48 && b <= 57 { return b - 48; }
    if b >= 97 && b <= 102 { return b - 87; }
    if b >= 65 && b <= 70 { return b - 55; }
    return -1;
}

// Wire twin of scan_chunked: same ceilings, same errors, same refusal
// rules, but offsets are into `buf[0..n]` and bounded by `n`, never by
// the wire's full capacity -- bytes past `n` haven't arrived yet and
// must not be read. Chunk data is described by (body_lo, end) for the
// caller's own single copy instead of being assembled here. Chunked
// request bodies are rare on this path (and bounded by the buffer
// either way); keeping one framing decision and one copy is the volume
// win, not re-implementing the walker twice.
fn scan_chunked_wire(buf: wire, n: int, start: int) -> result[Framing, str] {
    let cap = len(buf);
    if n > cap {
        n = cap;
    }
    let i = start;
    while true {
        let eol = find_crlf_wire_n(buf, i, n);
        if eol < 0 {
            if bare_lf_wire(buf, i, n) {
                return err("bare LF in chunk size line");
            }
            if n - i > MAX_CHUNK_LINE {
                return err("chunk size line too long");
            }
            return ok(incomplete(-1));
        }
        if eol + 2 - i > MAX_CHUNK_LINE {
            return err("chunk size line too long");
        }
        if bare_lf_wire(buf, i, eol) {
            return err("bare LF in chunk size line");
        }
        let size = 0;
        let digits = 0;
        let j = i;
        while j < eol && hex_val(buf[j]) >= 0 {
            if digits == 15 {
                return err("chunk size too large");
            }
            size = size * 16 + hex_val(buf[j]);
            digits = digits + 1;
            j = j + 1;
        }
        if digits == 0 {
            return err("malformed chunk size");
        }
        while j < eol && is_ows(buf[j]) {
            j = j + 1;
        }
        if j < eol && buf[j] != 59 {
            return err("malformed chunk size");
        }
        i = eol + 2;

        if size == 0 {
            let tstart = i;
            while true {
                let teol = find_crlf_wire_n(buf, i, n);
                if teol < 0 {
                    if bare_lf_wire(buf, i, n) {
                        return err("bare LF in trailer");
                    }
                    if n - tstart > MAX_TRAILERS {
                        return err("trailers too large");
                    }
                    return ok(incomplete(-1));
                }
                if bare_lf_wire(buf, i, teol) {
                    return err("bare LF in trailer");
                }
                if teol == i {
                    return ok(Framing { complete: true, end: i + 2, need: -1,
                                        body: b"", body_lo: start });
                }
                if teol + 2 - tstart > MAX_TRAILERS {
                    return err("trailers too large");
                }
                i = teol + 2;
            }
        }

        if i + size + 2 > n {
            return ok(incomplete(-1));
        }
        if buf[i + size] != 13 || buf[i + size + 1] != 10 {
            return err("chunk data not followed by CRLF");
        }
        i = i + size + 2;
    }
    return err("unreachable");
}

fn bare_lf_wire(raw: wire, from: int, to: int) -> bool {
    let i = from;
    while i < to {
        if raw[i] == 10 {
            if i == from || raw[i - 1] != 13 {
                return true;
            }
        }
        i = i + 1;
    }
    return false;
}

// A line feed without its carriage return. Lenient parsers accept it and
// strict ones do not, which is exactly the disagreement smuggling needs.
fn bare_lf(raw: bytes, from: int, to: int) -> bool {
    let i = from;
    while i < to {
        if raw[i] == 10 && (i == 0 || raw[i - 1] != 13) {
            return true;
        }
        i = i + 1;
    }
    return false;
}

// Joined pairwise rather than appended one by one: a body of many tiny
// chunks would otherwise be copied once per chunk.
fn concat_parts(parts: [bytes]) -> bytes {
    if len(parts) == 0 {
        return b"";
    }
    let cur = parts;
    while len(cur) > 1 {
        let next: [bytes] = [];
        let k = 0;
        while k + 1 < len(cur) {
            push(next, cur[k] + cur[k + 1]);
            k = k + 2;
        }
        if k < len(cur) {
            push(next, cur[k]);
        }
        cur = next;
    }
    return cur[0];
}

fn scan_chunked(raw: bytes, start: int) -> result[Framing, str] {
    let i = start;
    let parts: [bytes] = [];
    while true {
        let eol = find_crlf(raw, i);
        if eol < 0 {
            if bare_lf(raw, i, len(raw)) {
                return err("bare LF in chunk size line");
            }
            if len(raw) - i > MAX_CHUNK_LINE {
                return err("chunk size line too long");
            }
            return ok(incomplete(-1));
        }
        if eol - i > MAX_CHUNK_LINE {
            return err("chunk size line too long");
        }
        if bare_lf(raw, i, eol) {
            return err("bare LF in chunk size line");
        }
        let size = 0;
        let digits = 0;
        let j = i;
        while j < eol && hex_val(raw[j]) >= 0 {
            // 15 hex digits cannot overflow; no chunk is anywhere near that
            if digits == 15 {
                return err("chunk size too large");
            }
            size = size * 16 + hex_val(raw[j]);
            digits = digits + 1;
            j = j + 1;
        }
        if digits == 0 {
            return err("malformed chunk size");
        }
        while j < eol && is_ows(raw[j]) {
            j = j + 1;
        }
        if j < eol && raw[j] != 59 {           // anything but ';' extensions
            return err("malformed chunk size");
        }
        i = eol + 2;

        if size == 0 {
            // Trailer fields, then an empty line. Read and discarded: merging
            // them into headers the handler already trusts would let a
            // trailer rewrite a header after it was checked.
            let tstart = i;
            while true {
                let teol = find_crlf(raw, i);
                if teol < 0 {
                    if bare_lf(raw, i, len(raw)) {
                        return err("bare LF in trailer");
                    }
                    if len(raw) - tstart > MAX_TRAILERS {
                        return err("trailers too large");
                    }
                    return ok(incomplete(-1));
                }
                if bare_lf(raw, i, teol) {
                    return err("bare LF in trailer");
                }
                if teol == i {
                    return ok(Framing { complete: true, end: i + 2, need: -1,
                                        body: concat_parts(parts), body_lo: 0 });
                }
                if teol + 2 - tstart > MAX_TRAILERS {
                    return err("trailers too large");
                }
                i = teol + 2;
            }
        }

        if i + size + 2 > len(raw) {
            return ok(incomplete(-1));
        }
        if raw[i + size] != 13 || raw[i + size + 1] != 10 {
            return err("chunk data not followed by CRLF");
        }
        push(parts, raw[i..i + size]);
        i = i + size + 2;
    }
    return err("unreachable");
}

// Frames and parses the head in buf[0..n] into `hd`: "" once the head
// is complete and valid, "need more" while its blank line has not
// arrived, else the request's error.
fn frame_head_wire(buf: wire, n: int, hd: WireHead) -> str {
    let sep = find_blank_line_wire(buf, n);
    if sep < 0 {
        return "need more";
    }
    return parse_head_wire(buf, sep, n, hd);
}

fn frame(raw: bytes, hs: HeaderScan, sep: int,
         version: str) -> result[Framing, str] {
    let body_start = sep + 4;
    if hs.has_transfer_encoding {
        if !hs.te_is_chunked {
            // The value is NOT echoed: it is client-controlled, and servers
            // pass read errors to bad_request, which embeds the message in a
            // JSON string unescaped.
            return err("unsupported Transfer-Encoding");
        }
        if hs.has_content_length {
            return err("both Transfer-Encoding and Content-Length");
        }
        if version == "HTTP/1.0" {
            return err("Transfer-Encoding in an HTTP/1.0 request");
        }
        return scan_chunked(raw, body_start);
    }
    if !hs.has_content_length {
        return ok(Framing { complete: true, end: body_start, need: body_start,
                            body: b"", body_lo: body_start });
    }
    // cl_lo/cl_hi are offsets into `raw` (scan_headers walked it directly,
    // not the sliced-out raw_headers), so they're read from raw here, not
    // from hs.raw_headers.
    let clr = parse_digits(raw, hs.cl_lo, hs.cl_hi);
    guard let cl = clr else let e = err_of(clr) {
        return err("bad Content-Length: " + e);
    }
    let end = body_start + cl;
    if len(raw) < end {
        return ok(incomplete(end));
    }
    return ok(Framing { complete: true, end: end, need: end,
                        body: raw[body_start..end], body_lo: body_start });
}

gc struct Head {
    method: str,
    path: str,
    version: str,
    hs: HeaderScan,
    headers: bytes,
    sep: int,
}

// The socket path's parse of one request, in ONE object. `read` and
// `read_frame` used to thread it through four results -- Head,
// HeaderScan, Framing, and frame_head_wire's re-wrap of the first --
// and in slang every ok()/err() is an allocation, as is each struct
// inside one: seven per request, on top of the fields themselves.
// Now each parse attempt allocates one WireHead (after its bytes have
// arrived -- see `read` on why that placement matters), and the helpers
// below fill it and return their error as a str ("" = none). Private to
// this file:
// every field is meaningful only after the helper that writes it
// returned "", and `parse` (the bytes path) keeps Head/HeaderScan.
gc struct WireHead {
    // parse_head_wire
    method: str,
    path: str,
    version: str,
    headers: bytes,
    sep: int,
    // scan_headers_wire: HeaderScan's verdicts, same meanings
    has_content_length: bool,
    cl_lo: int,
    cl_hi: int,
    has_transfer_encoding: bool,
    te_is_chunked: bool,
    conn: int,
    headers_end: int,
    // frame_body_wire: Framing's verdict, same meanings
    complete: bool,
    end: int,
    need: int,
    body: bytes,
}

fn new_wire_head() -> WireHead {
    return WireHead {
        method: "", path: "", version: "", headers: b"", sep: 0,
        has_content_length: false, cl_lo: 0, cl_hi: 0,
        has_transfer_encoding: false, te_is_chunked: false, conn: 0,
        headers_end: 0,
        complete: false, end: 0, need: 0, body: b""
    };
}

// The method in raw[0..hi] as a str. The common methods come back as
// literals -- static, never allocated, and indistinguishable to a
// caller since str == compares content -- so a GET costs nothing
// here. Methods are case-sensitive (RFC 9110 9.1), so anything else,
// "get" included, is copied out exactly as it arrived.
// RFC 9110 tchar: what a method may be made of. Anything else -- a
// quote, a backslash, a control byte such as ESC -- would reach handlers
// and logs inside the method str, so a request line carrying one is
// refused like any other malformed one.
fn is_tchar(c: int) -> bool {
    return (c >= 48 && c <= 57) || (c >= 65 && c <= 90) || (c >= 97 && c <= 122) ||
           c == 33 || c == 35 || c == 36 || c == 37 || c == 38 || c == 39 ||
           c == 42 || c == 43 || c == 45 || c == 46 || c == 94 || c == 95 ||
           c == 96 || c == 124 || c == 126;
}

fn method_token_wire(raw: wire, hi: int) -> bool {
    let i = 0;
    while i < hi {
        if !is_tchar(raw[i] as int) {
            return false;
        }
        i = i + 1;
    }
    return hi > 0;
}

fn method_token_bytes(raw: bytes, hi: int) -> bool {
    let i = 0;
    while i < hi {
        if !is_tchar(raw[i] as int) {
            return false;
        }
        i = i + 1;
    }
    return hi > 0;
}

fn method_from_wire(raw: wire, hi: int) -> str {
    if hi == 3 {
        if raw[0] == 71 && raw[1] == 69 && raw[2] == 84 {
            return "GET";
        }
        if raw[0] == 80 && raw[1] == 85 && raw[2] == 84 {
            return "PUT";
        }
    } else if hi == 4 {
        if raw[0] == 80 && raw[1] == 79 && raw[2] == 83 && raw[3] == 84 {
            return "POST";
        }
        if raw[0] == 72 && raw[1] == 69 && raw[2] == 65 && raw[3] == 68 {
            return "HEAD";
        }
    } else if hi == 5 {
        if raw[0] == 80 && raw[1] == 65 && raw[2] == 84 && raw[3] == 67 &&
           raw[4] == 72 {
            return "PATCH";
        }
    } else if hi == 6 {
        if raw[0] == 68 && raw[1] == 69 && raw[2] == 76 && raw[3] == 69 &&
           raw[4] == 84 && raw[5] == 69 {
            return "DELETE";
        }
    } else if hi == 7 {
        if raw[0] == 79 && raw[1] == 80 && raw[2] == 84 && raw[3] == 73 &&
           raw[4] == 79 && raw[5] == 78 && raw[6] == 83 {
            return "OPTIONS";
        }
    }
    return strings.from_wire(raw, 0, hi);
}

// "HTTP/1.1" or "HTTP/1.0" as a literal when raw[lo..hi] is exactly
// that, else "": the only two versions `read` accepts, matched in
// place rather than copied out and then compared.
fn version_from_wire(raw: wire, lo: int, hi: int) -> str {
    if hi - lo != 8 {
        return "";
    }
    if raw[lo] != 72 || raw[lo + 1] != 84 || raw[lo + 2] != 84 ||
       raw[lo + 3] != 80 || raw[lo + 4] != 47 || raw[lo + 5] != 49 ||
       raw[lo + 6] != 46 {
        return "";
    }
    if raw[lo + 7] == 49 {
        return "HTTP/1.1";
    }
    if raw[lo + 7] == 48 {
        return "HTTP/1.0";
    }
    return "";
}

fn parse_head_wire(raw: wire, sep: int, n: int, hd: WireHead) -> str {
    let cap = len(raw);
    if n > cap {
        n = cap;
    }
    if sep > n {
        return "need more";
    }
    // eol == sep is a request with no header lines: the request line's
    // own CRLF begins the blank line. Valid (the bytes path, parse_head,
    // takes it too); the header scan below then covers nothing.
    let eol = find_crlf_wire(raw, 0);
    if eol < 0 || eol > sep {
        return "malformed request line";
    }
    let sp1 = -1;
    let i = 0;
    while i < eol {
        if raw[i] == 32 {
            sp1 = i;
            break;
        }
        i = i + 1;
    }
    if sp1 <= 0 {
        return "malformed request line";
    }
    if !method_token_wire(raw, sp1) {
        return "malformed request line: the method is not a token";
    }
    let sp2 = -1;
    let j = eol - 1;
    while j > sp1 {
        if raw[j] == 32 {
            sp2 = j;
            break;
        }
        j = j - 1;
    }
    if sp2 <= sp1 + 1 || sp2 + 1 >= eol {
        return "malformed request line";
    }
    // `n` bounds every read: bytes past it haven't arrived yet even
    // when the wire is larger. The path is the one field always copied
    // out (one allocation, straight from the socket buffer); method and
    // version are usually literals, see their helpers.
    let version = version_from_wire(raw, sp2 + 1, eol);
    if version == "" {
        return "unsupported version";
    }
    if sp2 == sp1 + 1 {
        return "empty path";
    }
    let se = scan_headers_wire(raw, eol + 2, sep, hd);
    if se != "" {
        return se;
    }
    // The header block is one bytes copy for the block `header()`
    // searches, not one per field. Consumed length is headers_end -
    // start (the blank line's own CRLF excluded, same as the bytes
    // path). Both `read` and `read_frame` pay it: the socket buffer is
    // compacted before they return, so nothing can be left pointing
    // into it.
    let start = eol + 2;
    hd.method = method_from_wire(raw, sp1);
    hd.path = strings.from_wire(raw, sp1 + 1, sp2);
    hd.version = version;
    hd.headers = to_bytes(raw[start..hd.headers_end]);
    hd.sep = sep;
    return "";
}

fn parse_head(raw: bytes, sep: int) -> result[Head, str] {
    let line_end = find_crlf(raw, 0);
    if line_end < 0 || line_end > sep {
        return err("malformed request line");
    }
    let sp1 = byteutil.find(raw, 0, 32);
    if sp1 < 0 || sp1 >= line_end {
        return err("malformed request line: no method");
    }
    if !method_token_bytes(raw, sp1) {
        return err("malformed request line: the method is not a token");
    }
    let sp2 = byteutil.find(raw, sp1 + 1, 32);
    if sp2 < 0 || sp2 >= line_end {
        return err("malformed request line: no path");
    }
    if sp1 == 0 || sp2 == sp1 + 1 {
        return err("malformed request line");
    }
    // Trimmed by moving the bounds, not by slicing: same tolerance for
    // trailing OWS the trim_ows call here used to give, without the two
    // allocations it cost.
    let vlo2 = sp2 + 1;
    let vhi2 = line_end;
    while vlo2 < vhi2 && is_ows(raw[vlo2]) {
        vlo2 = vlo2 + 1;
    }
    while vhi2 > vlo2 && is_ows(raw[vhi2 - 1]) {
        vhi2 = vhi2 - 1;
    }
    let ver = strings.from_bytes(raw, vlo2, vhi2);
    if ver != "HTTP/1.0" && ver != "HTTP/1.1" {
        return err("unsupported HTTP version");
    }
    let hr = scan_headers(raw, line_end + 2, sep);
    guard let hs = hr else let e = err_of(hr) {
        return err("header: " + e);
    }
    return ok(Head { method: strings.from_bytes(raw, 0, sp1),
                     path: strings.from_bytes(raw, sp1 + 1, sp2),
                     version: ver, hs: hs, headers: b"", sep: sep });
}

// The value at a match strings.find_field already found: from just past
// its colon to the line's end, OWS-trimmed, one allocation. Shared by
// header() and header_or() below, which differ only in what a miss does.
fn value_at(raw: bytes, at: int) -> str {
    let eol = find_crlf(raw, at);
    if eol < 0 {
        eol = len(raw);
    }
    let vlo = at;
    let vhi = eol;
    while vlo < vhi && is_ows(raw[vlo]) {
        vlo = vlo + 1;
    }
    while vhi > vlo && is_ows(raw[vhi - 1]) {
        vhi = vhi - 1;
    }
    return strings.from_bytes(raw, vlo, vhi);
}

pub fn header(r: Request, name: str) -> opt[str] {
    let at = strings.find_field(r.raw_headers, name);
    if at < 0 {
        return none;
    }
    return some(value_at(r.raw_headers, at));
}

// header()'s two real call sites (Ctx.header in zokor, the WebSocket
// handshake) are both `header(...) ?? fallback` already -- this is that,
// without the opt allocation `??` unwraps.
pub fn header_or(r: Request, name: str, fallback: str) -> str {
    let at = strings.find_field(r.raw_headers, name);
    if at < 0 {
        return fallback;
    }
    return value_at(r.raw_headers, at);
}

// Every header a request carries, as a map -- built fresh on each call by
// scanning raw_headers once. Nothing in either repo iterates a request's
// headers today (confirmed by grep), which is what makes "built on
// demand" the right default over a cached field: a cache nothing reads
// is pure cost. Walks the same line shape scan_headers does, for a
// different reason (that one validates and extracts two offsets; this
// one assumes an already-valid block and extracts every name and value)
// -- kept as two functions rather than one parameterized by what to do
// with each line, which would obscure both to save repeating six lines.
pub fn headers(r: Request) -> map[str]str {
    let out: map[str]str = {};
    let raw = r.raw_headers;
    let n = len(raw);
    let i = 0;
    while i < n {
        let eol = find_crlf(raw, i);
        if eol < 0 || eol == i {
            return out;
        }
        let colon = byteutil.find(raw, i, 58);
        if colon < 0 || colon >= eol {
            return out;
        }
        let name = header_name(raw, i, colon);
        out[name] = value_at(raw, colon + 1);
        i = eol + 2;
    }
    return out;
}

fn header_part_ok(s: str) -> bool {
    let b = to_bytes(s);
    let i = 0;
    while i < len(b) {
        if b[i] == 13 || b[i] == 10 {
            return false;
        }
        i = i + 1;
    }
    return true;
}

// Builds a Request from a map the way the eager parser builds one off the
// wire: a header name or value may not contain CR or LF (an application-
// or test-constructed header gets no such check for free the way one
// read off the wire does -- this is where that rule lives for this
// path), and a name may not contain the colon that separates it from its
// value on the wire. Both are a real hazard, not a theoretical one, now
// that raw_headers is what a request's headers actually are: a value
// containing "\r\n" would be concatenated straight into the block below
// as a SECOND header line -- injection -- if it weren't rejected first.
pub fn request(method: str, path: str, version: str,
               headers: map[str]str, body: bytes) -> result[Request, str] {
    let sb = builder.new_bytes();
    for k, v in headers {
        if byteutil.find(to_bytes(k), 0, 58) >= 0 {
            return err("header name contains ':': '" + k + "'");
        }
        if !header_part_ok(k) {
            return err("header name contains CR or LF: '" + k + "'");
        }
        if !header_part_ok(v) {
            return err("header value contains CR or LF (header '" + k + "')");
        }
        sb.write_str(k);
        sb.write_str(": ");
        sb.write_str(v);
        sb.write_str("\r\n");
    }
    return ok(Request { method: method, path: path, version: version,
                        raw_headers: sb.finish(), body: body });
}

// Framing offsets for one request inside `raw`, with NOTHING
// materialised: no method/path/version strs, no header copies. The
// request line is validated (two spaces, HTTP/1.x token); the header
// block is validated by scan_headers; the body is framed by frame().
// Callers that need strs (logging, tests) use parse(); the server
// path matches/routes directly on these offsets -- see path_matches
// and method_is below -- so the ~10 framing strs per request never
// exist.
pub fn parse_frame(raw: bytes) -> result[Frame, str] {
    if len(raw) == 0 {
        return err("empty request");
    }
    let sep = find_blank_line(raw);
    if sep < 0 {
        return err("missing header terminator");
    }
    let line_end = find_crlf(raw, 0);
    if line_end < 0 || line_end > sep {
        return err("malformed request line");
    }
    let sp1 = -1;
    let sp2 = -1;
    let i = 0;
    while i < line_end {
        if raw[i] == 32 {
            if sp1 < 0 {
                sp1 = i;
            } else {
                sp2 = i;
            }
        }
        i = i + 1;
    }
    if sp1 < 0 || sp2 < 0 {
        return err("malformed request line");
    }
    if !method_token_bytes(raw, sp1) {
        return err("malformed request line: the method is not a token");
    }
    if sp2 + 1 >= line_end {
        return err("malformed request line");
    }
    let vstart = sp2 + 1;
    let vlen = line_end - vstart;
    if vlen != 8 {
        return err("unsupported version");
    }
    if to_str(raw[vstart..line_end]) != "HTTP/1.0" &&
       to_str(raw[vstart..line_end]) != "HTTP/1.1" {
        return err("unsupported version");
    }
    let ver = 0;
    if raw[line_end - 1] == 49 {
        ver = 1;
    } else if raw[line_end - 1] != 48 {
        return err("unsupported version");
    }
    let hr = framing_ok(raw, line_end + 2, sep);
    guard let hs = hr else let e = err_of(hr) {
        return err(e);
    }
    // framing_ok returns a HeaderScan with empty raw_headers: frame()
    // only reads the CL/TE verdict + offsets, which is all it sets.
    let fr = frame(raw, hs, sep, ver_str(ver));
    guard let f = fr else let e = err_of(fr) {
        return err("body: " + e);
    }
    if !f.complete {
        return err("truncated body");
    }
    let body_start = sep + 4;
    // Chunked bodies decode OUT of the raw bytes (reassembled), so the
    // frame carries the decoded copy; identity bodies slice the raw in
    // place -- see frame_body. has_decoded tells them apart.
    let has_d = false;
    let dec: bytes = b"";
    if hs.has_transfer_encoding && hs.te_is_chunked {
        has_d = true;
        dec = f.body;
    }
    return ok(Frame {
        line_end: line_end,
        head_end: sep,
        body_start: body_start,
        body_end: body_start + len(f.body),
        version: ver,
        has_decoded: has_d,
        decoded: dec
    });
}

fn ver_str(v: int) -> str {
    if v == 0 {
        return "HTTP/1.0";
    }
    return "HTTP/1.1";
}

// Is this frame's method exactly `want` (e.g. "GET"), compared in
// place -- no method str is ever built. Takes a line_end int (not a
// Frame) so both Frame and WireFrame callers share it.
pub fn method_is(raw: bytes, f: Frame, want: str) -> bool {
    return method_is_at(raw, f.line_end, want);
}

pub fn method_is_at(raw: bytes, line_end: int, want: str) -> bool {
    if len(want) == 3 {
        if want == "GET" {
            return line_end >= 3 && raw[0] == 71 && raw[1] == 69 &&
                   raw[2] == 84 && raw[3] == 32;
        }
        if want == "PUT" {
            return line_end >= 3 && raw[0] == 80 && raw[1] == 85 &&
                   raw[2] == 84 && raw[3] == 32;
        }
    }
    if len(want) == 4 {
        if want == "POST" {
            return line_end >= 4 && raw[0] == 80 && raw[1] == 79 &&
                   raw[2] == 83 && raw[3] == 84 && raw[4] == 32;
        }
        if want == "HEAD" {
            return line_end >= 4 && raw[0] == 72 && raw[1] == 69 &&
                   raw[2] == 65 && raw[3] == 68 && raw[4] == 32;
        }
    }
    let wb = to_bytes(want);
    let i = 0;
    while i < len(wb) {
        if raw[i] != wb[i] {
            return false;
        }
        i = i + 1;
    }
    if raw[len(wb)] != 32 {
        return false;
    }
    let sp = 0;
    while sp < line_end && raw[sp] != 32 {
        sp = sp + 1;
    }
    return sp == len(wb);
}

// Is this frame's path exactly `want` (bytes compared in place, query
// string ignored -- matches path.strip_query semantics)? No path str.
// The two hot paths (`/` and `/users/`-prefixed) compare inline with
// no to_bytes at all; anything else falls through to the general
// compare, which still costs one to_bytes of `want`. Route fpaths
// could precompute that bytes once at registration -- the next step
// if `/users/:id` still shows hot after this.
pub fn path_is(raw: bytes, f: Frame, want: str) -> bool {
    return path_is_at(raw, f.line_end, want);
}

pub fn path_is_at(raw: bytes, line_end: int, want: str) -> bool {
    if want == "/" {
        let sp1 = 0;
        while sp1 < line_end && raw[sp1] != 32 {
            sp1 = sp1 + 1;
        }
        let start = sp1 + 1;
        if start >= line_end {
            return false;
        }
        if raw[start] != 47 {
            return false;
        }
        let nx = start + 1;
        if nx >= line_end {
            return false;
        }
        // "/" exactly, or "/?query": path Is query-stripped, so a
        // query string still matches.
        return raw[nx] == 32 || raw[nx] == 63;
    }
    let sp1 = 0;
    while sp1 < line_end && raw[sp1] != 32 {
        sp1 = sp1 + 1;
    }
    let start = sp1 + 1;
    let sp2 = start;
    while sp2 < line_end && raw[sp2] != 32 {
        sp2 = sp2 + 1;
    }
    let end = sp2;
    let q = start;
    while q < end {
        if raw[q] == 63 {
            end = q;
        }
        q = q + 1;
    }
    let wb = to_bytes(want);
    if end - start != len(wb) {
        return false;
    }
    let i = 0;
    while i < len(wb) {
        if raw[start + i] != wb[i] {
            return false;
        }
        i = i + 1;
    }
    return true;
}

// The :id in "/users/:id" for a frame already known to match that
// shape -- the ONE allocation the params map used to cost per route
// scanned. Returns "" when the shape does not match.
pub fn path_param(raw: bytes, f: Frame, prefix: str) -> str {
    return path_param_at(raw, f.line_end, prefix);
}

pub fn path_param_at(raw: bytes, line_end: int, prefix: str) -> str {
    if prefix == "/users/" {
        let sp1 = 0;
        while sp1 < line_end && raw[sp1] != 32 {
            sp1 = sp1 + 1;
        }
        let start = sp1 + 1;
        let sp2 = start;
        while sp2 < line_end && raw[sp2] != 32 {
            sp2 = sp2 + 1;
        }
        let end = sp2;
        let q = start;
        while q < end {
            if raw[q] == 63 {
                end = q;
            }
            q = q + 1;
        }
        // "/users/" is 7 bytes: compare inline, no to_bytes.
        if end - start <= 7 {
            return "";
        }
        if raw[start] != 47 || raw[start + 1] != 117 || raw[start + 2] != 115 ||
           raw[start + 3] != 101 || raw[start + 4] != 114 || raw[start + 5] != 115 ||
           raw[start + 6] != 47 {
            return "";
        }
        return to_str(raw[start + 7..end]);
    }
    let sp1 = 0;
    while sp1 < line_end && raw[sp1] != 32 {
        sp1 = sp1 + 1;
    }
    let start = sp1 + 1;
    let sp2 = start;
    while sp2 < line_end && raw[sp2] != 32 {
        sp2 = sp2 + 1;
    }
    let end = sp2;
    let q = start;
    while q < end {
        if raw[q] == 63 {
            end = q;
        }
        q = q + 1;
    }
    let pb = to_bytes(prefix);
    if end - start <= len(pb) {
        return "";
    }
    let i = 0;
    while i < len(pb) {
        if raw[start + i] != pb[i] {
            return "";
        }
        i = i + 1;
    }
    return to_str(raw[start + len(pb)..end]);
}

// The method bytes as a str: the ONE framing str frame dispatch
// needs (to map to the Method enum). Everything else matches in
// place; this is 1 alloc where parse() spent ~10. Takes line_end so
// Frame and WireFrame share it.
pub fn frame_method(raw: bytes, f: Frame) -> str {
    return frame_method_at(raw, f.line_end);
}

pub fn frame_method_at(raw: bytes, line_end: int) -> str {
    let sp = 0;
    while sp < line_end && raw[sp] != 32 {
        sp = sp + 1;
    }
    return to_str(raw[0..sp]);
}

// The full Request for a frame, built ONCE for the route that runs:
// method/path/version strs, raw_headers slice, body slice. serve()
// callers already hold one; serve_frame builds one -- never both.
// Takes explicit offsets so Frame and WireFrame share it.
pub fn frame_request(raw: bytes, f: Frame) -> Request {
    return frame_request_at(raw, f.line_end, f.head_end, frame_body(raw, f));
}

pub fn frame_request_at(raw: bytes, line_end: int, head_end: int,
                        body: bytes) -> Request {
    let sp1 = 0;
    while sp1 < line_end && raw[sp1] != 32 {
        sp1 = sp1 + 1;
    }
    let pstart = sp1 + 1;
    let sp2 = pstart;
    while sp2 < line_end && raw[sp2] != 32 {
        sp2 = sp2 + 1;
    }
    let vstart = sp2 + 1;
    return Request {
        method: to_str(raw[0..sp1]),
        path: to_str(raw[pstart..sp2]),
        version: to_str(raw[vstart..line_end]),
        raw_headers: raw[line_end + 2..head_end],
        body: body
    };
}

pub fn frame_version(f: Frame) -> int {
    return f.version;
}

pub fn frame_body(raw: bytes, f: Frame) -> bytes {
    if f.has_decoded {
        return f.decoded;
    }
    return raw[f.body_start..f.body_end];
}

// The Request for a WireFrame: method/path already parsed, body
// already sliced -- no offsets, no raw, no second copy. headers
// rides along (one block copy, same as read -- the wire is
// compacted before return, so there is nothing to materialise
// from later). version comes from the flag (no version str is
// stored).
pub fn wire_request(f: WireFrame) -> Request {
    let v = "HTTP/1.1";
    if f.version == 0 {
        v = "HTTP/1.0";
    }
    return Request {
        method: f.method,
        path: f.path,
        version: v,
        raw_headers: f.headers,
        body: f.body
    };
}

pub fn frame_raw_headers(raw: bytes, f: Frame, line_end: int) -> bytes {
    return raw[line_end + 2..f.head_end];
}

pub fn parse(raw: bytes) -> result[Request, str] {
    if len(raw) == 0 {
        return err("empty request");
    }
    let sep = find_blank_line(raw);
    if sep < 0 {
        return err("missing header terminator");
    }
    let hr = parse_head(raw, sep);
    guard let head = hr else let e = err_of(hr) {
        return err(e);
    }
    let fr = frame(raw, head.hs, sep, head.version);
    guard let f = fr else let e = err_of(fr) {
        return err("body: " + e);
    }
    if !f.complete {
        return err("truncated body");
    }
    return ok(Request {
        method: head.method,
        path: head.path,
        version: head.version,
        raw_headers: head.hs.raw_headers,
        body: f.body
    });
}

// Assembled through a builder, not by `+`.
//
// Every `+` on bytes allocates a new buffer and copies everything written
// so far into it, so building a response header by header re-copied the
// whole response once per header -- on every response the server sends.
// This is the same quadratic assembly `builder` was added to fix
// elsewhere; the stdlib's own HTTP path still had it.
//
// A builder rather than a `[bytes]` and one `strings.join_bytes`: the
// list form was tried and measured slower, because a piece per header is
// an allocation per header before anything is joined.
//
// This is the standalone/TLS path (`demo/main.sl` calls it directly) and
// `write`'s fallback for a response too large for its caller's arena.
// `write` itself does not call this when the response fits -- see `emit`
// below, which skips these allocations entirely.
fn content_len_name() -> str {
    return "content-length";
}

fn conn_name() -> str {
    return "connection";
}

fn content_type_name() -> str {
    return "content-type";
}

fn location_name() -> str {
    return "location";
}

fn extra_line_name(line: str) -> str {
    let b = to_bytes(line);
    let i = 0;
    while i < len(b) && b[i] != 58 {
        i = i + 1;
    }
    return to_str(b[0..i]);
}

fn extra_line_value(line: str) -> str {
    let b = to_bytes(line);
    let j = 0;
    while j < len(b) && b[j] != 58 {
        j = j + 1;
    }
    j = j + 1;
    while j < len(b) && (b[j] == 32 || b[j] == 9) {
        j = j + 1;
    }
    return to_str(b[j..]);
}

fn response_extra_filtered(r: Response) -> [str] {
    let skip_ct = len(r.content_type) > 0;
    let skip_loc = len(r.location) > 0;
    if skip_loc {
        skip_ct = false;
    }
    let out: [str] = [];
    for line in r.extra {
        let nm = lower_ascii(extra_line_name(line));
        if nm == content_len_name() {
            continue;
        }
        if nm == conn_name() {
            continue;
        }
        if skip_ct && nm == content_type_name() {
            continue;
        }
        if skip_loc && nm == location_name() {
            continue;
        }
        push(out, line);
    }
    return out;
}

// The value of a one-line "name: value" header whose value starts at
// `at` (strings.find_field's result): leading OWS skipped, the rest kept
// as written -- extra_line_value's rule, without re-finding the colon.
fn line_value_at(lb: bytes, at: int) -> str {
    let v = at;
    while v < len(lb) && (lb[v] == 32 || lb[v] == 9) {
        v = v + 1;
    }
    return strings.from_bytes(lb, v, len(lb));
}

// 1xx, 204 and 304 have no content (RFC 9110 6.4.1). They are written
// with no Content-Length -- 8.6 forbids one on 1xx and 204, and on a 304
// unless it equals the 200's -- and with no body bytes whatever the
// Response holds, which would otherwise be read as the start of the
// next response on the connection.
fn has_no_content(status: i32) -> bool {
    return status < 200 || status == 204 || status == 304;
}

// A Date the handler set itself is the one sent; otherwise the writer
// adds the current one (RFC 9110 6.6.1: an origin server with a clock
// sends Date on every response). Names written through with_header are
// lower case; the other spellings cover raw `extra` lines.
fn has_date_line(r: Response) -> bool {
    for line in r.extra {
        if strings.has_prefix(line, "date:") || strings.has_prefix(line, "Date:") ||
           strings.has_prefix(line, "DATE:") {
            return true;
        }
    }
    return false;
}

// The Date value the bytes paths write: "" when the handler set its own.
fn date_for(r: Response) -> str {
    if has_date_line(r) {
        return "";
    }
    return time.http_date();
}

fn response_conn(r: Response) -> str {
    let i = len(r.extra) - 1;
    while i >= 0 {
        let lb = to_bytes(r.extra[i]);
        let at = strings.find_field(lb, conn_name());
        if at >= 0 {
            return line_value_at(lb, at);
        }
        i = i - 1;
    }
    return "keep-alive";
}

fn response_block(r: Response) -> bytes {
    let bb = builder.new_bytes();
    if len(r.location) > 0 {
        bb.write_str("location: ");
        bb.write_str(r.location);
        bb.write_str("\r\n");
    } else if len(r.content_type) > 0 {
        bb.write_str("content-type: ");
        bb.write_str(r.content_type);
        bb.write_str("\r\n");
    }
    for line in response_extra_filtered(r) {
        bb.write_str(line);
        bb.write_str("\r\n");
    }
    return bb.finish();
}

pub fn resp_headers(r: Response) -> map[str]str {
    let out: map[str]str = {};
    if len(r.location) > 0 {
        out["location"] = r.location;
    } else if len(r.content_type) > 0 {
        out["content-type"] = r.content_type;
    }
    for line in r.extra {
        let b = to_bytes(line);
        let k = 0;
        while k < len(b) && b[k] != 58 {
            k = k + 1;
        }
        if k >= len(b) {
            continue;
        }
        let name = lower_ascii(to_str(b[0..k]));
        let v = k + 1;
        while v < len(b) && (b[v] == 32 || b[v] == 9) {
            v = v + 1;
        }
        out[name] = to_str(b[v..]);
    }
    return out;
}

pub fn resp_header(r: Response, name: str) -> opt[str] {
    let want = lower_ascii(name);
    if want == "content-type" && len(r.content_type) > 0 && len(r.location) == 0 {
        return some(r.content_type);
    }
    if want == "location" && len(r.location) > 0 {
        return some(r.location);
    }
    let i = extra_field_line(r, want);
    if i < 0 {
        return none;
    }
    let lb = to_bytes(r.extra[i]);
    return some(line_value_at(lb, strings.find_field(lb, want)));
}

// The index of the last extra line named `want` (lowercase), or -1: the
// lookup resp_header and has_resp_header share, matching each name in
// place (strings.find_field) rather than lowercasing a copy of it.
fn extra_field_line(r: Response, want: str) -> int {
    let i = len(r.extra) - 1;
    while i >= 0 {
        if strings.find_field(to_bytes(r.extra[i]), want) >= 0 {
            return i;
        }
        i = i - 1;
    }
    return -1;
}

pub fn has_resp_header(r: Response, name: str) -> bool {
    let want = lower_ascii(name);
    if want == "content-type" && len(r.content_type) > 0 && len(r.location) == 0 {
        return true;
    }
    if want == "location" && len(r.location) > 0 {
        return true;
    }
    return extra_field_line(r, want) >= 0;
}

// Serializes a response, omitting any body when `send_body` is false
// (for HEAD responses).
pub fn serialize_for(r: Response, send_body: bool) -> bytes {
    return head_or_all(serialize_sized(r), r, send_body);
}

// Default RFC 9110 reason phrase for an HTTP status code.
pub fn reason_phrase(status: i32) -> str {
    if status == 100 { return "Continue"; }
    if status == 101 { return "Switching Protocols"; }
    if status == 200 { return "OK"; }
    if status == 201 { return "Created"; }
    if status == 202 { return "Accepted"; }
    if status == 204 { return "No Content"; }
    if status == 206 { return "Partial Content"; }
    if status == 301 { return "Moved Permanently"; }
    if status == 302 { return "Found"; }
    if status == 303 { return "See Other"; }
    if status == 304 { return "Not Modified"; }
    if status == 307 { return "Temporary Redirect"; }
    if status == 308 { return "Permanent Redirect"; }
    if status == 400 { return "Bad Request"; }
    if status == 401 { return "Unauthorized"; }
    if status == 403 { return "Forbidden"; }
    if status == 404 { return "Not Found"; }
    if status == 405 { return "Method Not Allowed"; }
    if status == 408 { return "Request Timeout"; }
    if status == 413 { return "Content Too Large"; }
    if status == 415 { return "Unsupported Media Type"; }
    if status == 429 { return "Too Many Requests"; }
    if status == 500 { return "Internal Server Error"; }
    if status == 501 { return "Not Implemented"; }
    if status == 502 { return "Bad Gateway"; }
    if status == 503 { return "Service Unavailable"; }
    if status == 504 { return "Gateway Timeout"; }
    return "OK";
}

// Incrementally frames one request from `raw`. Returns `ok(none)` when
// more wire bytes are needed, or `ok(some(Incoming))` with `filled`
// set to the exact number of wire bytes consumed.
pub fn parse_stream(raw: bytes, max_body: int) -> result[opt[Incoming], str] {
    let nothing: opt[Incoming] = none;
    if len(raw) == 0 {
        return ok(nothing);
    }
    let sep = find_blank_line(raw);
    if sep < 0 {
        if len(raw) > 65536 {
            return err("headers too large");
        }
        return ok(nothing);
    }
    if sep > 65536 {
        return err("headers too large");
    }
    let hr = parse_head(raw, sep);
    guard let head = hr else let e = err_of(hr) {
        return err(e);
    }
    if head.hs.has_content_length && max_body > 0 {
        let clr = parse_digits(raw, head.hs.cl_lo, head.hs.cl_hi);
        guard let cl = clr else let e = err_of(clr) {
            return err("body: bad Content-Length: " + e);
        }
        if cl > max_body {
            return err("body too large");
        }
    }
    let fr = frame(raw, head.hs, sep, head.version);
    guard let f = fr else let e = err_of(fr) {
        return err("body: " + e);
    }
    if !f.complete {
        if max_body > 0 && len(raw) - (sep + 4) > max_body * 4 + 65536 {
            return err("body too large");
        }
        return ok(nothing);
    }
    if max_body > 0 && len(f.body) > max_body {
        return err("body too large");
    }
    return ok(some(Incoming {
        req: Request {
            method: head.method,
            path: head.path,
            version: head.version,
            raw_headers: head.hs.raw_headers,
            body: f.body
        },
        filled: f.end
    }));
}

// True for RFC 9110 section 7.6.1 hop-by-hop header field names.
pub fn is_hop_by_hop(name: str) -> bool {
    let k = lower_ascii(name);
    return k == "connection" || k == "keep-alive" ||
           k == "proxy-authenticate" || k == "proxy-authorization" ||
           k == "proxy-connection" || k == "te" ||
           k == "trailer" || k == "transfer-encoding" ||
           k == "upgrade";
}

// Splits a comma-separated `Connection` header value into lowercase
// OWS-trimmed header tokens.
pub fn connection_tokens(val: str) -> [str] {
    let out: [str] = [];
    let raw = to_bytes(val);
    let n = len(raw);
    let i = 0;
    while i < n {
        let start = i;
        while i < n && raw[i] != 44 {
            i = i + 1;
        }
        let lo = start;
        let hi = i;
        while lo < hi && is_ows(raw[lo]) {
            lo = lo + 1;
        }
        while hi > lo && is_ows(raw[hi - 1]) {
            hi = hi - 1;
        }
        if hi > lo {
            push(out, strings.from_bytes_lower(raw, lo, hi));
        }
        i = i + 1;
    }
    return out;
}

// Ordered `[name_lower, value]` pairs from `r.raw_headers`, preserving
// repeated header names without collapsing them into a map.
pub fn header_pairs(r: Request) -> [[str]] {
    let out: [[str]] = [];
    let raw = r.raw_headers;
    let n = len(raw);
    let i = 0;
    while i < n {
        let eol = find_crlf(raw, i);
        if eol < 0 || eol == i {
            return out;
        }
        let colon = byteutil.find(raw, i, 58);
        if colon < 0 || colon >= eol {
            return out;
        }
        let name = header_name(raw, i, colon);
        let val = value_at(raw, colon + 1);
        push(out, [name, val]);
        i = eol + 2;
    }
    return out;
}

pub fn serialize(r: Response) -> bytes {
    return serialize_sized(r);
}

// The old builder path, kept for the differential test: must stay
// byte-identical to serialize_sized() above for every shape.
pub fn serialize_builder(r0: Response) -> bytes {
    let r = clean_response(r0);
    let sb2 = builder.new_bytes();
    sb2.write_str("HTTP/1.1 ");
    sb2.write_str(to_str(r.status));
    sb2.write_str(" ");
    sb2.write_str(r.status_text);
    sb2.write_str("\r\n");
    let date = date_for(r);
    if len(date) > 0 {
        sb2.write_str("date: ");
        sb2.write_str(date);
        sb2.write_str("\r\n");
    }
    sb2.write(response_block(r));
    if has_no_content(r.status) {
        sb2.write_str("Connection: ");
        sb2.write_str(response_conn(r));
        sb2.write_str("\r\n\r\n");
        return sb2.finish();
    }
    sb2.write_str("Content-Length: ");
    sb2.write_str(to_str(len(r.body)));
    sb2.write_str("\r\nConnection: ");
    sb2.write_str(response_conn(r));
    sb2.write_str("\r\n\r\n");
    sb2.write(r.body);
    return sb2.finish();
}

// Writes one non-negative int as ASCII decimal into a builder.
fn push_int(sb: builder.Bytes, v: int) -> int {
    if v == 0 {
        sb.write_str("0");
        return 0;
    }
    let digits: [int] = [];
    let n = v;
    while n > 0 {
        push(digits, 48 + (n % 10));
        n = n / 10;
    }
    let i = len(digits) - 1;
    while i >= 0 {
        sb.write_byte(digits[i]);
        i = i - 1;
    }
    return 0;
}

// Serialize with a handful of allocations, not ~40: size the response
// first (status line + headers + framing + body, all cheap integer
// arithmetic over lengths -- see emit_len below), allocate exactly
// that many bytes with strings.bytes_zero (one header plus one
// buffer -- no throwaway str), then fill by slice assignment. The old
// builder path stays below as serialize_builder for the differential
// test; this is what `serialize` and `write`'s fallback call, so an
// oversized response costs a few allocations instead of ~40.
//
// The remaining handful is load-bearing, not waste: one to_bytes per
// fill_str piece (the str->bytes copy the compiler cannot fuse), one
// filtered-extra list, and the response_conn scan's own line strs.
// Counting them is what keeps this honest -- see the probe notes.
pub fn serialize_sized(r0: Response) -> bytes {
    let r = clean_response(r0);
    let date = date_for(r);
    let need = emit_len(r, date);
    let out = strings.bytes_zero(need);
    let off = 0;
    off = fill_str(out, off, "HTTP/1.1 ");
    off = fill_int(out, off, r.status);
    off = fill_str(out, off, " ");
    off = fill_str(out, off, r.status_text);
    off = fill_str(out, off, "\r\n");
    if len(date) > 0 {
        off = fill_str(out, off, "date: ");
        off = fill_str(out, off, date);
        off = fill_str(out, off, "\r\n");
    }
    off = fill_block(out, off, r);
    if has_no_content(r.status) {
        off = fill_str(out, off, "Connection: ");
        off = fill_str(out, off, response_conn(r));
        off = fill_str(out, off, "\r\n\r\n");
        return out;
    }
    off = fill_str(out, off, "Content-Length: ");
    off = fill_int(out, off, len(r.body));
    off = fill_str(out, off, "\r\nConnection: ");
    off = fill_str(out, off, response_conn(r));
    off = fill_str(out, off, "\r\n\r\n");
    off = fill_bytes(out, off, r.body);
    return out;
}

fn digits_len(v: int) -> int {
    if v < 10 {
        return 1;
    }
    if v < 100 {
        return 2;
    }
    if v < 1000 {
        return 3;
    }
    if v < 10000 {
        return 4;
    }
    if v < 100000 {
        return 5;
    }
    if v < 1000000 {
        return 6;
    }
    if v < 10000000 {
        return 7;
    }
    if v < 100000000 {
        return 8;
    }
    if v < 1000000000 {
        return 9;
    }
    return 10;
}

// Exact byte length emit()/serialize_sized() will write: status line,
// shaped content-type/location line, filtered extra lines (each plus
// its CRLF -- see response_block), framing, body. Must stay in lock
// step with fill_block below; the arena test's differential check pins
// them together through serialize().
fn emit_len(r: Response, date: str) -> int {
    let n = len("HTTP/1.1 ") + digits_len(r.status) + 1 + len(r.status_text) + 2;
    if len(date) > 0 {
        n = n + len("date: ") + len(date) + 2;
    }
    if len(r.location) > 0 {
        n = n + len("location: ") + len(r.location) + 2;
    } else if len(r.content_type) > 0 {
        n = n + len("content-type: ") + len(r.content_type) + 2;
    }
    for line in response_extra_filtered(r) {
        n = n + len(line) + 2;
    }
    if has_no_content(r.status) {
        return n + len("Connection: ") + len(response_conn(r)) + 4;
    }
    n = n + len("Content-Length: ") + digits_len(len(r.body));
    n = n + len("\r\nConnection: ") + len(response_conn(r)) + 4;
    return n + len(r.body);
}

fn fill_str(out: bytes, off: int, s: str) -> int {
    let b = to_bytes(s);
    let i = 0;
    while i < len(b) {
        out[off + i] = b[i];
        i = i + 1;
    }
    return off + len(b);
}

fn fill_int(out: bytes, off: int, v: int) -> int {
    if v == 0 {
        out[off] = 48;
        return off + 1;
    }
    let start = off;
    let n = v;
    while n > 0 {
        out[off] = 48 + (n % 10);
        off = off + 1;
        n = n / 10;
    }
    let lo = start;
    let hi = off - 1;
    while lo < hi {
        let t = out[lo];
        out[lo] = out[hi];
        out[hi] = t;
        lo = lo + 1;
        hi = hi - 1;
    }
    return off;
}

fn fill_bytes(out: bytes, off: int, b: bytes) -> int {
    let i = 0;
    while i < len(b) {
        out[off + i] = b[i];
        i = i + 1;
    }
    return off + len(b);
}

fn fill_block(out: bytes, off: int, r: Response) -> int {
    if len(r.location) > 0 {
        off = fill_str(out, off, "location: ");
        off = fill_str(out, off, r.location);
        off = fill_str(out, off, "\r\n");
    } else if len(r.content_type) > 0 {
        off = fill_str(out, off, "content-type: ");
        off = fill_str(out, off, r.content_type);
        off = fill_str(out, off, "\r\n");
    }
    for line in response_extra_filtered(r) {
        off = fill_str(out, off, line);
        off = fill_str(out, off, "\r\n");
    }
    return off;
}

// JSON-ESCAPE-SHARED: `"` -> `\"`, `\` -> `\\`, controls -> `\n` etc.
// `bad_request_bytes` uses this so an error message never passes
// through a str `+` chain; zokor's error envelope uses the same
// routine via `escape_json_bytes` below.
fn escape_json_into(bb: builder.Bytes, msg: bytes) -> int {
    let start = 0;
    let i = 0;
    let n = len(msg);
    while i < n {
        let c = msg[i];
        // Fast path first: printable non-quote, non-backslash bytes
        // (letters, digits, '/', ':', '-', the id charset) never
        // escape. One compare, no str alloc -- the old shape built
        // an `esc` str per byte position and measured len() on it.
        if c != 34 && c != 92 && c >= 32 {
            i = i + 1;
            continue;
        }
        if c == 34 {
            if i > start {
                bb.write(msg[start..i]);
            }
            bb.write_str("\\\"");
            start = i + 1;
        } else if c == 92 {
            if i > start {
                bb.write(msg[start..i]);
            }
            bb.write_str("\\\\");
            start = i + 1;
        } else if c == 10 {
            if i > start {
                bb.write(msg[start..i]);
            }
            bb.write_str("\\n");
            start = i + 1;
        } else if c == 13 {
            if i > start {
                bb.write(msg[start..i]);
            }
            bb.write_str("\\r");
            start = i + 1;
        } else if c == 9 {
            if i > start {
                bb.write(msg[start..i]);
            }
            bb.write_str("\\t");
            start = i + 1;
        } else if c < 32 {
            if i > start {
                bb.write(msg[start..i]);
            }
            bb.write_str("\\u00" + hex2(c));
            start = i + 1;
        }
        i = i + 1;
    }
    if n > start {
        bb.write(msg[start..n]);
    }
    return 0;
}

fn hex2(c: int) -> str {
    let digits = "0123456789abcdef";
    let d = to_bytes(digits);
    let hi = d[(c / 16) % 16];
    let lo = d[c % 16];
    let out: bytes = b"..";
    out[0] = hi;
    out[1] = lo;
    return to_str(out);
}

// The escaped form of `msg` as bytes, for a caller that already holds
// bytes and wants the quoted payload without a str in between.
pub fn escape_json_bytes(msg: bytes) -> bytes {
    let bb = builder.new_bytes();
    escape_json_into(bb, msg);
    return bb.finish();
}

fn compact_wire(buf: wire, used: int, filled: int) -> int {
    if used <= 0 {
        return filled;
    }
    let n = filled - used;
    // Pipelined bytes are the exception, not the rule: wrk/ab send
    // one request per connection turn, so used == filled and there
    // is nothing to move. Skip the loop rather than memmoving zero
    // bytes (the loop is cheap but the bounds check per iteration
    // is not free at 70k rps).
    if n <= 0 {
        return 0;
    }
    let i = 0;
    while i < n {
        buf[i] = buf[used + i];
        i = i + 1;
    }
    return n;
}

pub fn with_headers(r: Response, lines: [str]) -> Response {
    for line in lines {
        push(r.extra, line);
    }
    return r;
}

pub fn with_header(r: Response, name: str, value: str) -> Response {
    let nm = lower_ascii(name);
    if nm == "content-type" && len(r.location) == 0 && len(r.extra) == 0 {
        r.content_type = value;
        return r;
    }
    if nm == "location" {
        r.location = value;
        return r;
    }
    if nm == "content-type" || nm == "location" {
        push(r.extra, nm + ": " + value);
        return r;
    }
    push(r.extra, nm + ": " + value);
    return r;
}

pub fn without_header(r: Response, name: str) -> Response {
    let want = lower_ascii(name);
    if want == "content-type" {
        r.content_type = "";
    }
    if want == "location" {
        r.location = "";
    }
    let kept: [str] = [];
    for line in r.extra {
        if lower_ascii(extra_line_name(line)) != want {
            push(kept, line);
        }
    }
    r.extra = kept;
    return r;
}

// conn_value_wire over bytes: the same verdict (1 = "close", 2 =
// "keep-alive", 3 = anything else) for a header block already copied
// out of the wire, compared in place.
fn conn_value(raw: bytes, vlo: int, vhi: int) -> int {
    let n = vhi - vlo;
    if n == 5 {
        if lower_byte(raw[vlo]) == 99 && lower_byte(raw[vlo + 1]) == 108 &&
           lower_byte(raw[vlo + 2]) == 111 && lower_byte(raw[vlo + 3]) == 115 &&
           lower_byte(raw[vlo + 4]) == 101 {
            return 1;
        }
        return 3;
    }
    if n == 10 {
        if lower_byte(raw[vlo]) == 107 && lower_byte(raw[vlo + 1]) == 101 &&
           lower_byte(raw[vlo + 2]) == 101 && lower_byte(raw[vlo + 3]) == 112 &&
           lower_byte(raw[vlo + 4]) == 45 && lower_byte(raw[vlo + 5]) == 97 &&
           lower_byte(raw[vlo + 6]) == 108 && lower_byte(raw[vlo + 7]) == 105 &&
           lower_byte(raw[vlo + 8]) == 118 && lower_byte(raw[vlo + 9]) == 101 {
            return 2;
        }
        return 3;
    }
    return 3;
}

// A header block's Connection verdict: 0 = absent, else conn_value's.
// The line is the one header(r, "connection") would pick, its value
// OWS-trimmed the way value_at trims it -- same answer as lowercasing
// header()'s str, without the opt, the str, or the lowercased copy.
fn conn_of(raw: bytes) -> int {
    let at = strings.find_field(raw, "connection");
    if at < 0 {
        return 0;
    }
    let vhi = find_crlf(raw, at);
    if vhi < 0 {
        vhi = len(raw);
    }
    let vlo = at;
    while vlo < vhi && is_ows(raw[vlo]) {
        vlo = vlo + 1;
    }
    while vhi > vlo && is_ows(raw[vhi - 1]) {
        vhi = vhi - 1;
    }
    return conn_value(raw, vlo, vhi);
}

// Whether the connection should close after answering `r`: HTTP/1.1
// stays open unless the client sent `Connection: close`, HTTP/1.0 closes
// unless it sent `Connection: keep-alive` (either case-insensitive, OWS
// trimmed; with the header repeated, the one `header()` returns decides).
// Allocates nothing.
pub fn wants_close(r: Request) -> bool {
    let conn = conn_of(r.raw_headers);
    if r.version == "HTTP/1.0" {
        // 1.0 closes unless keep-alive was asked for.
        return conn != 2;
    }
    // 1.1 stays unless close was asked for.
    return conn == 1;
}

// The close decision off the ALREADY-PARSED head: same rules as
// wants_close, but decided from the scan's own conn verdict --
// not even the find_field pass. conn: 0 = absent, 1 = "close",
// 2 = "keep-alive", 3 = other.
fn wants_close_head(hd: WireHead) -> bool {
    if hd.version == "HTTP/1.0" {
        return hd.conn != 2;
    }
    return hd.conn == 1;
}

// The int-flag twin, for callers holding a version str rather than
// a Head (read_frame's WireFrame.version). Same rules; the block is
// passed explicitly because there is no Head in scope.
pub fn version_flag_of(v: str) -> int {
    if v == "HTTP/1.0" {
        return 0;
    }
    return 1;
}

// The close decision straight off framed bytes: same rules as
// wants_close, but no Request, no header str -- the connection line
// is compared in place and only its value (rare, and only when
// present) costs one allocation. read_frame uses this so the serve
// loop never builds a Request just to learn the connection closes.
fn wants_close_frame(raw: bytes, f: Frame) -> bool {
    return wants_close_scan(raw, f.head_end, f.version);
}

// Shared close check over a framed head copy: `head_end` is the
// blank-line offset (sep), `version` the 0/1 flag. Scans the header
// block (past the request line's own CRLF) in place; find_field
// slices the block once, a present value costs its own one
// allocation, an absent one costs nothing.
fn wants_close_scan(raw: bytes, head_end: int, version: int) -> bool {
    let le = find_crlf(raw, 0);
    if le < 0 || le + 2 > head_end {
        return version == 0;
    }
    let at = strings.find_field(raw[le + 2..head_end], "connection");
    if at < 0 {
        return version == 0;
    }
    let v = value_at(raw, le + 2 + at);
    if version == 0 {
        return lower_ascii(v) != "keep-alive";
    }
    return lower_ascii(v) == "close";
}

// `read` knows this request's `Content-Length` value as an integer
// without allocating a `str` for the digits; mirrors `parse_digits`
// but returns -1 instead of an error since `read` treats a malformed
// value as no body.
fn content_length_wire(raw: wire, lo: int, hi: int) -> int {
    if hi <= lo {
        return -1;
    }
    let v = 0;
    let i = lo;
    while i < hi {
        let d = raw[i] - 48;
        if d < 0 || d > 9 {
            return -1;
        }
        v = v * 10 + d;
        i = i + 1;
    }
    return v;
}

// `read` frames the body directly on the socket buffer: same rules as
// `frame` (chunked-only-TE, no TE+CL, no TE-on-1.0, CL length, empty),
// but the offsets are into `buf[0..n]` and the body is one copy out,
// never via an intermediate head-bytes. Reads the head parse_head_wire
// left in `hd` and writes Framing's verdict back into it (see
// WireHead): "" or the error.
fn frame_body_wire(buf: wire, n: int, hd: WireHead) -> str {
    let cap = len(buf);
    if n > cap {
        n = cap;
    }
    let body_start = hd.sep + 4;
    if body_start > n {
        return wire_need(hd, body_start);
    }
    if hd.has_transfer_encoding {
        if !hd.te_is_chunked {
            return "unsupported transfer coding";
        }
        if hd.has_content_length {
            return "Transfer-Encoding and Content-Length together";
        }
        if hd.version == "HTTP/1.0" {
            return "transfer-encoding on HTTP/1.0";
        }
        let cr = scan_chunked_wire(buf, n, body_start);
        guard let fr = cr else {
            return err_of(cr);
        }
        if !fr.complete {
            if fr.need > 0 {
                if fr.need > len(buf) {
                    return "request too large for buffer";
                }
                return wire_need(hd, fr.need);
            }
            // Incomplete, size unknown: read more unless the buffer is
            // already full, in which case this request cannot fit.
            // scan_chunked_wire refuses an oversized size line or
            // trailers itself once they exceed the buffer, so reaching
            // here with a full buffer means the body genuinely needs
            // more room than exists.
            if n >= len(buf) {
                return "request too large for buffer";
            }
            return wire_need(hd, -1);
        }
        // Chunked bodies arrive discontiguous (size lines, CRLFs between
        // chunks), so unlike the CL path there is no single range to copy:
        // reassemble from the framed ranges. One copy per chunk, same as
        // the bytes path's concat_parts, but straight out of the wire.
        let parts: [bytes] = [];
        let ci = body_start;
        while ci < fr.end {
            let eol = find_crlf_wire(buf, ci);
            if eol < 0 || eol >= fr.end {
                break;
            }
            let size = 0;
            let digits = 0;
            let j = ci;
            while j < eol && hex_val(buf[j]) >= 0 {
                size = size * 16 + hex_val(buf[j]);
                digits = digits + 1;
                j = j + 1;
            }
            if digits == 0 {
                break;
            }
            ci = eol + 2;
            if size == 0 {
                break;
            }
            push(parts, to_bytes(buf[ci..ci + size]));
            ci = ci + size + 2;
        }
        return wire_framed(hd, fr.end, concat_parts(parts));
    }
    if hd.has_content_length {
        let cl = content_length_wire(buf, hd.cl_lo, hd.cl_hi);
        if cl < 0 {
            return "bad Content-Length";
        }
        // A declared body larger than the buffer is refused, not waited
        // on: read() would otherwise recv forever into a wire that cannot
        // hold it. Same rule the old path enforced via read_more.
        if body_start + cl > len(buf) {
            return "request too large for buffer";
        }
        let end = body_start + cl;
        if n < end {
            return wire_need(hd, end);
        }
        // The copy here is earned: a real body the handler will read.
        // GETs never take this branch (no Content-Length -- the empty
        // return below). `Content-Length: 0` shares that empty body:
        // b"" is a static, where to_bytes of an empty range is still
        // an allocation.
        if cl == 0 {
            return wire_framed(hd, end, b"");
        }
        return wire_framed(hd, end, to_bytes(buf[body_start..end]));
    }
    return wire_framed(hd, body_start, b"");
}

// frame_body_wire's two outcomes, the Framing values it used to return:
// more bytes wanted (`need` in all, or -1 while the size is unknown), or
// the body framed, the message ending at `end`.
fn wire_need(hd: WireHead, need: int) -> str {
    hd.complete = false;
    hd.end = 0;
    hd.need = need;
    hd.body = b"";
    return "";
}

fn wire_framed(hd: WireHead, end: int, body: bytes) -> str {
    hd.complete = true;
    hd.end = end;
    hd.need = end;
    hd.body = body;
    return "";
}

// read_frame: read's framing, plus the parsed head the router matches
// on. Implemented INSIDE read's loop shape (not as read-plus-copy):
// read compacts the buffer before returning, so after read there is
// no head left to copy -- buf[0..filled] is the NEXT request. This
// duplicates read's loop deliberately (same scans, same errors, same
// close rules), and the duplication is the contract: any change to
// read's framing must land here too.
//
// What differs from read: on a complete frame the method/path strs
// and the header block + body are COPIED OUT of the wire ONCE --
// the same strs + copies read already pays (hd.method/path,
// hd.headers, hd.body) -- and NO separate message copy is made.
// The old shape did to_bytes(buf[0..end]) PLUS parse_frame over the
// copy PLUS wants_close_scan over the copy: a full second framing
// pass and a whole-message copy per request. Now the WireFrame
// carries what the router needs directly: method/path strs for the
// enum + Request build, headers/body slices for the Ctx. Routing
// matches on strs (==), never on raw bytes -- no path_is_at rescan,
// no per-route to_bytes. The message copy is gone entirely.
//
// Chunked bodies: hd.body IS the reassembled copy (one alloc the
// old path also spent); the WireFrame body is that copy directly.
// Three deadlines, not one, because "how long should this wait" has
// three different honest answers depending on what the connection is
// doing: idle_deadline while nothing has arrived at all yet (a kept-
// alive connection between requests, or a fresh one that never sends
// anything -- this is the one that should be generous, since a real
// client legitimately sits idle between requests); header_deadline
// once bytes have started arriving but the request line and headers
// aren't complete yet; body_deadline once the headers are in but a
// declared body hasn't fully arrived. header_deadline and
// body_deadline are both the tight, slow-loris-shaped ones -- a
// client that has started a request and then trickles it in a byte at
// a time is not the same risk as one that hasn't sent anything yet,
// and idle_deadline being long must not become an amplifier for that.
// Recomputed fresh every loop iteration rather than tracked as a
// separate flag: frame_head_wire's own re-parse of the same (only
// ever growing) buffer already answers "is the header complete yet"
// idempotently, so re-deriving which phase this recv is in from that
// costs nothing extra and can't drift out of sync with it.
pub fn read_frame(c: &mut link, buf: wire, filled: int,
                  idle_deadline: until, header_deadline: until,
                  body_deadline: until) -> result[WireFrame, str] {
    let n = filled;
    while true {
        let header_ok = false;
        if n > 0 {
            // A fresh WireHead per attempt, made after the bytes arrived:
            // see read's comment on why it must never wait out a recv.
            let hd = new_wire_head();
            let he = frame_head_wire(buf, n, hd);
            if he != "" && he != "need more" {
                return err(he);
            }
            if he == "" {
                header_ok = true;
                let fe = frame_body_wire(buf, n, hd);
                if fe != "" {
                    return err(fe);
                }
                if !hd.complete {
                    if hd.need > 0 && hd.need > len(buf) {
                        return err("request too large for buffer");
                    }
                } else {
                    let close = wants_close_head(hd);
                    let rest = compact_wire(buf, hd.end, n);
                    return ok(WireFrame {
                        line_end: 0,
                        head_end: hd.sep,
                        body_start: 0,
                        body_end: 0,
                        end: hd.end,
                        version: version_flag_of(hd.version),
                        close: close,
                        filled: rest,
                        method: hd.method,
                        path: hd.path,
                        headers: hd.headers,
                        body: hd.body
                    });
                }
            }
        }
        if n >= len(buf) {
            // Reachable only when the request line + headers
            // themselves never completed (the blank line was never
            // found) before the buffer filled -- the body-too-large
            // case above already returns separately, and it's the
            // only other way "not complete" can reach this point, so
            // by elimination a distinct message is safe here: a
            // caller wanting a 431 vs 413 distinction (RFC 9110
            // 10.5.11 vs 6.5.11) can tell these apart by text, same
            // as it already tells "connection closed" apart from
            // "truncated request" below.
            return err("request headers too large for buffer");
        }
        let dl = idle_deadline;
        if n > 0 {
            dl = header_deadline;
        }
        if header_ok {
            dl = body_deadline;
        }
        let tail = buf[n..];
        let rr = c.recv(tail, dl);
        guard let m = rr else let e = err_of(rr) {
            return err("recv: " + to_str(e));
        }
        if m == 0 {
            if n == 0 {
                return err("connection closed");
            }
            return err("truncated request");
        }
        n = n + m;
    }
}



pub fn read(c: &mut link, buf: wire, filled: int, deadline: until) -> result[Incoming, str] {
    let n = filled;
    while true {
        if n > 0 {
            // Hot path: frame head + body directly on the socket buffer.
            // No head-bytes copy, no per-field slices: the path
            // materializes straight out of the wire (method and version
            // are usually literals), the header block is the single block
            // copy `header()` searches, and the body is one copy out.
            // `parse` keeps the bytes path; this is the socket path.
            //
            // The WireHead is made here, once bytes are in, and dies
            // before the next recv -- never hoisted above the loop. A
            // kept-alive connection spends most of its life parked in
            // recv; an object live across that park is there when a
            // minor collection runs, gets promoted, and every young str
            // and bytes the parse then stores into it is promoted with
            // it (the store is an old->young edge). Hoisted, it promoted
            // 25x more objects under 200 connections of POSTs and cost
            // /echo 11% of its throughput. A partial request pays one
            // WireHead per attempt instead, as the results it replaced
            // did.
            let hd = new_wire_head();
            let he = frame_head_wire(buf, n, hd);
            if he != "" && he != "need more" {
                return err(he);
            }
            // "need more": head not fully arrived yet -- read more below.
            if he == "" {
                let fe = frame_body_wire(buf, n, hd);
                if fe != "" {
                    return err(fe);
                }
                if !hd.complete {
                    if hd.need > 0 && hd.need > len(buf) {
                        return err("request too large for buffer");
                    }
                    // else: body not fully arrived yet -- read more below.
                } else {
                    let req = Request {
                        method: hd.method,
                        path: hd.path,
                        version: hd.version,
                        raw_headers: hd.headers,
                        body: hd.body
                    };
                    let rest = compact_wire(buf, hd.end, n);
                    return ok(Incoming { req: req, filled: rest });
                }
            }
        }
        if n >= len(buf) {
            return err("request too large for buffer");
        }
        let tail = buf[n..];
        let rr = c.recv(tail, deadline);
        guard let m = rr else let e = err_of(rr) {
            return err("recv: " + to_str(e));
        }
        if m == 0 {
            if n == 0 {
                return err("connection closed");
            }
            return err("truncated request");
        }
        n = n + m;
    }
}

// Writes into `w` starting at `off` and returns the offset just past what
// was written -- the TRUE length of the piece, whether or not `w` had
// room for all of it. That's what makes `emit` below one implementation
// for two passes: called with a zero-length probe wire, every put_*
// silently writes nothing (there is no room) but `off` still advances by
// each piece's real length, so the function returns the response's exact
// total size without writing a byte of it. Called again with a wire that
// size, the same calls this time have all the room they need and every
// byte lands.
fn put_str(w: wire, off: int, s: str) -> int {
    wire_put(w, off, s);
    return off + len(s);
}
fn put_bytes(w: wire, off: int, b: bytes) -> int {
    wire_put_bytes(w, off, b);
    return off + len(b);
}

// The integer twin: serializes `v` as ASCII digits straight into the
// wire, no `to_str` allocation. Same probe/fill contract: `off`
// advances by the true digit count either way. Single ASCII bytes go
// through one-byte wires: `wire_put(w, at, "5")` is one call, not one
// allocation (string literals are constants, not GC values).
fn put_byte(w: wire, off: int, b: int) -> int {
    if b == 48 {
        wire_put(w, off, "0");
    } else if b == 49 {
        wire_put(w, off, "1");
    } else if b == 50 {
        wire_put(w, off, "2");
    } else if b == 51 {
        wire_put(w, off, "3");
    } else if b == 52 {
        wire_put(w, off, "4");
    } else if b == 53 {
        wire_put(w, off, "5");
    } else if b == 54 {
        wire_put(w, off, "6");
    } else if b == 55 {
        wire_put(w, off, "7");
    } else if b == 56 {
        wire_put(w, off, "8");
    } else {
        wire_put(w, off, "9");
    }
    return off + 1;
}

fn put_int(w: wire, off: int, v: int) -> int {
    if v == 0 {
        return put_byte(w, off, 48);
    }
    let neg = false;
    let u = v;
    if v < 0 {
        neg = true;
        u = -v;
    }
    let digits = 0;
    let t = u;
    while t > 0 {
        digits = digits + 1;
        t = t / 10;
    }
    let total = digits;
    let at = off;
    if neg {
        wire_put(w, off, "-");
        at = off + 1;
        total = total + 1;
    }
    let i = 0;
    while i < digits {
        let p = 1;
        let k = 0;
        while k < digits - 1 - i {
            p = p * 10;
            k = k + 1;
        }
        let d = (u / p) % 10 + 48;
        put_byte(w, at + i, d);
        i = i + 1;
    }
    return off + total;
}

// SHAPE-CHECK (fast response path -- the only definition): true when
// `r` is exactly what `text_response` builds -- a content-type, an
// empty extra list, and no location. No map, no scan: three field
// reads. A response that gained a header via with_header carries it in
// `extra`, so it can never take the fixed layout by mistake; the
// connection value still rides along through `conn`, never changing
// the shape decision.
fn is_fast_response(r: Response) -> bool {
    if len(r.location) > 0 {
        return false;
    }
    if len(r.extra) > 0 {
        return false;
    }
    return len(r.content_type) > 0;
}

fn fast_content_type(r: Response) -> str {
    return r.content_type;
}

fn fast_conn(r: Response) -> str {
    return response_conn(r);
}

// EMIT (general response path): `emit` and `serialize` are two
// implementations of the same byte layout that must never disagree --
// see tests/http_write_arena, which sends every response shape through
// both and compares. `emit_into` above is the third: the fixed
// fast-path layout (status line, one content-type, content-length,
// connection, blank line, body) written straight into the caller's
// arena with no map, no integer str, and no intermediate bytes.
// `write` uses it when the response has exactly the shape
// `text_response` builds; anything else falls back to
// `emit`/`serialize` unchanged.
//
// EMIT-GENERAL-CONTRACT: one implementation serving both the size
// pass and the fill pass keeps them from drifting apart under
// maintenance -- a future field added to one and not the other is
// exactly the bug two implementations would eventually grow. Must
// stay byte-identical to serialize(): same order, same
// case-insensitive Connection skip (a capitalised user header is
// filtered and its value rides the single trailing Connection line
// via response_conn, never emitted twice).
//
// EMIT-INTO-CONTRACT (fixed fast-path layout): status line, one
// content-type, content-length, connection, blank line, body --
// written straight into the caller's wire with no map lookup, no
// integer str, and no intermediate bytes. Same probe/fill contract as
// `emit` (off advances by true lengths), same byte layout as
// `serialize` for this shape.
// EMIT-INTO (fixed fast-path layout): status line, one content-type,
// content-length, connection, blank line, body -- written straight
// into the caller's wire with no map lookup, no integer str, and no
// intermediate bytes. Same probe/fill contract as `emit` (off advances
// by true lengths), same byte layout as `serialize` for this shape.
//
// SHAPE-CHECK: `is_fast_response` is true when `r` has exactly the
// shape `text_response` builds -- one content-type header and nothing
// else the fast path would drop. The connection header is read, not
// matched: any value (or none) rides along through `conn`, so it
// never changes the shape decision.
fn emit_into(w: wire, status: i32, status_text: str, content_type: str,
             body: bytes, conn: str, send_body: bool) -> int {
    let off = 0;
    off = put_str(w, off, "HTTP/1.1 ");
    off = put_int(w, off, status);
    off = put_str(w, off, " ");
    off = put_str(w, off, status_text);
    off = put_str(w, off, "\r\ndate: ");
    off = time.put_http_date(w, off);
    off = put_str(w, off, "\r\ncontent-type: ");
    off = put_str(w, off, content_type);
    // has_no_content, inline: a call here costs a safepoint per pass
    if status < 200 || status == 204 || status == 304 {
        off = put_str(w, off, "\r\nConnection: ");
        off = put_str(w, off, conn);
        off = put_str(w, off, "\r\n\r\n");
        return off;
    }
    off = put_str(w, off, "\r\nContent-Length: ");
    off = put_int(w, off, len(body));
    off = put_str(w, off, "\r\nConnection: ");
    off = put_str(w, off, conn);
    off = put_str(w, off, "\r\n\r\n");
    if send_body {
        off = put_bytes(w, off, body);
    }
    return off;
}

// The general shape, written straight into `w` in one pass: the same
// bytes as response_block plus the trailer, but each extra line is
// copied to bytes once and its name matched in place
// (strings.find_field, case-insensitive), not rebuilt as a lowercased
// str -- that cost about 25 allocations a pass for one header, and
// write() makes two passes (size, then fill). Lines naming
// content-length or connection are dropped (the trailer writes those),
// as are content-type and location when the struct field already
// carries one; the last connection line's value is the Connection.
// Whether `line` could name content-length, connection, content-type or
// location: they all start with c or l, in any case. A prefix compare,
// so ruling a line out allocates nothing.
// Whether `line` could be one of the four names emit filters: they
// start with c or l, and find_field reads a name as everything before
// the first colon, so the colon is where "location" (8), "connection"
// (10), "content-type" (12) or "content-length" (14) would end it. That
// lets content-security-policy, cache-control or a cookie line through
// without the bytes copy the exact match needs.
fn maybe_special_line(line: str) -> bool {
    if !(strings.has_prefix(line, "c") || strings.has_prefix(line, "C") ||
         strings.has_prefix(line, "l") || strings.has_prefix(line, "L")) {
        return false;
    }
    let colon = strings.find(line, ":");
    return colon == 8 || colon == 10 || colon == 12 || colon == 14;
}

fn emit(r: Response, w: wire, add_date: bool, send_body: bool) -> int {
    let off = 0;
    off = put_str(w, off, "HTTP/1.1 ");
    off = put_int(w, off, r.status);
    off = put_str(w, off, " ");
    off = put_str(w, off, r.status_text);
    off = put_str(w, off, "\r\n");
    if add_date {
        off = put_str(w, off, "date: ");
        off = time.put_http_date(w, off);
        off = put_str(w, off, "\r\n");
    }
    let skip_ct = len(r.content_type) > 0;
    let skip_loc = len(r.location) > 0;
    if skip_loc {
        skip_ct = false;
        off = put_str(w, off, "location: ");
        off = put_str(w, off, r.location);
        off = put_str(w, off, "\r\n");
    } else if skip_ct {
        off = put_str(w, off, "content-type: ");
        off = put_str(w, off, r.content_type);
        off = put_str(w, off, "\r\n");
    }
    let conn = "keep-alive";
    for line in r.extra {
        // The four names this loop filters all start with c or l. Any
        // other line (x-request-id, the security headers, CORS) is
        // written as it is, without the bytes copy the name match needs:
        // that copy was 2 allocations per line per response.
        if !maybe_special_line(line) {
            off = put_str(w, off, line);
            off = put_str(w, off, "\r\n");
            continue;
        }
        let lb = to_bytes(line);
        if strings.find_field(lb, content_len_name()) >= 0 {
            continue;
        }
        let ca = strings.find_field(lb, conn_name());
        if ca >= 0 {
            conn = line_value_at(lb, ca);
            continue;
        }
        if skip_ct && strings.find_field(lb, content_type_name()) >= 0 {
            continue;
        }
        if skip_loc && strings.find_field(lb, location_name()) >= 0 {
            continue;
        }
        off = put_str(w, off, line);
        off = put_str(w, off, "\r\n");
    }
    // has_no_content, inline: a call here costs a safepoint per pass
    if r.status < 200 || r.status == 204 || r.status == 304 {
        off = put_str(w, off, "Connection: ");
        off = put_str(w, off, conn);
        off = put_str(w, off, "\r\n\r\n");
        return off;
    }
    off = put_str(w, off, "Content-Length: ");
    off = put_int(w, off, len(r.body));
    off = put_str(w, off, "\r\nConnection: ");
    off = put_str(w, off, conn);
    off = put_str(w, off, "\r\n\r\n");
    if send_body {
        off = put_bytes(w, off, r.body);
    }
    return off;
}

// serialize()'s GC allocations (~40 of them for a typical response, see
// serialize()'s own comment) replaced with two passes over the caller's
// own arena: size, then fill. If the response is larger than what's left
// of the arena, falls back to serialize() + send_bytes rather than
// letting a.wire(need) past capacity kill the task -- a slow response
// stays a slow response instead of becoming a dropped connection.
//
// Responses with exactly the `text_response` shape (one content-type,
// nothing else) take the fixed fast path above: no map iteration, no
// integer str, no intermediate bytes. Anything else uses the general
// `emit` below, unchanged.
// A static route's answer: status, content type, and body -- no
// Response struct, no extra list, nothing to shape-check. serve_conn
// gets one from serve_static and hands it straight to write_static,
// which sends the PREBUILT keep-alive rendering (assembled once at
// registration -- see static_render below) with one wire alloc and
// one memcpy. The static snapshot lives on the Route (see
// router.sl); this is just the per-request view of it.
pub gc struct StaticBody {
    status: i32,
    content_type: str,
    body: bytes,
    keep_alive: bytes,
}

// The static emit: the keep-alive rendering is prebuilt, not
// emitted. Hot path (HTTP/1.1 keep-alive, which is every wrk/ab
// request): one wire, one memcpy, one send -- no probe pass, no
// Response struct, no map, no integer str, no per-piece puts. The
// close variant (HTTP/1.0, Connection: close) is rare and pays the
// emit cost below; it never touches the hot path.
pub fn write_static(c: &mut link, b: StaticBody, a: &mut arena,
                    close: bool, deadline: until) -> result[int, fault] {
    if !close && len(b.keep_alive) > 0 {
        let at = static_date_at(b);
        if len(b.keep_alive) > a.left() {
            if at < 0 {
                return c.send_bytes(b.keep_alive, deadline);
            }
            // Too big for the arena: the head goes through a wire (a
            // wire_put_bytes copies only what fits it) with the date
            // filled in, the body after it. The rendering is shared by
            // every request and is never written to.
            let head = len(b.keep_alive) - static_body_len(b);
            if head > a.left() {
                return c.send_bytes(b.keep_alive, deadline);
            }
            let hw = a.wire(head);
            wire_put_bytes(hw, 0, b.keep_alive);
            time.put_http_date(hw, at);
            let hr = c.send(hw, deadline);
            guard let _sent = hr else {
                return hr;
            }
            return c.send_bytes(b.body, deadline);
        }
        let w = a.wire(len(b.keep_alive));
        wire_put_bytes(w, 0, b.keep_alive);
        if at >= 0 {
            time.put_http_date(w, at);
        }
        return c.send(w, deadline);
    }
    // Close variant only: HTTP/1.0 or Connection: close. Rare --
    // keep-alive never comes here -- so plain emit cost is fine.
    let sb = builder.new_bytes();
    sb.write_str("HTTP/1.1 ");
    sb.write_str(to_str(b.status));
    sb.write_str(" ");
    sb.write_str(status_text_of(b.status));
    sb.write_str("\r\ndate: ");
    sb.write_str(time.http_date());
    sb.write_str("\r\ncontent-type: ");
    sb.write_str(clean_field(b.content_type));
    if has_no_content(b.status) {
        sb.write_str("\r\nConnection: close\r\n\r\n");
        return c.send_bytes(sb.finish(), deadline);
    }
    sb.write_str("\r\nContent-Length: ");
    sb.write_str(to_str(len(b.body)));
    sb.write_str("\r\nConnection: close\r\n\r\n");
    sb.write(b.body);
    return c.send_bytes(sb.finish(), deadline);
}

// The keep-alive rendering, assembled ONCE at registration: status
// line, one content-type, content-length, connection, blank line,
// body -- the exact bytes write_static memcpys per request.
// status_text_of covers the statuses static routes return; the
// fallback ("OK") matches write_static's own close variant above,
// so the two can never disagree on a reason phrase.
pub fn static_render(status: i32, content_type: str, body: bytes) -> bytes {
    let sb = builder.new_bytes();
    sb.write_str("HTTP/1.1 ");
    sb.write_str(to_str(status));
    sb.write_str(" ");
    sb.write_str(status_text_of(status));
    sb.write_str("\r\ncontent-type: ");
    sb.write_str(clean_field(content_type));
    if has_no_content(status) {
        sb.write_str("\r\nConnection: keep-alive\r\n");
        sb.write_str(static_date_line());
        sb.write_str("\r\n");
        return sb.finish();
    }
    sb.write_str("\r\nContent-Length: ");
    sb.write_str(to_str(len(body)));
    sb.write_str("\r\nConnection: keep-alive\r\n");
    sb.write_str(static_date_line());
    sb.write_str("\r\n");
    sb.write(body);
    return sb.finish();
}

// The last header line of a prebuilt static rendering: `date: ` and a
// date, refreshed in place on every send. A rendering is shared by every
// request, so the date cannot be part of it; a renderer outside this
// package (zokor's, with its security headers) ends its header block
// with this line to get the same. Any other rendering is sent as it is.
pub fn static_date_line() -> str {
    return "date: " + time.http_date() + "\r\n";
}

// The body bytes at the end of a static rendering: none for a status
// that has no content, whatever the route holds.
fn static_body_len(b: StaticBody) -> int {
    if has_no_content(b.status) {
        return 0;
    }
    return len(b.body);
}

// Where write_static fills the date in `b.keep_alive`: right before the
// blank line and the body, when the header block ends with
// static_date_line's shape; -1 when it does not.
fn static_date_at(b: StaticBody) -> int {
    let ka = b.keep_alive;
    let at = len(ka) - static_body_len(b) - 4 - 29;
    if at < 6 || ka[at - 6] != 100 || ka[at - 5] != 97 || ka[at - 4] != 116 ||
       ka[at - 3] != 101 || ka[at - 2] != 58 || ka[at - 1] != 32 ||
       ka[at + 29] != 13 || ka[at + 30] != 10 {
        return -1;
    }
    return at;
}

// The status text for a static status without carrying the str on
// the StaticBody: the snapshot stores status + ctype + body, and the
// text is derived here. Covers the statuses static routes actually
// return; anything else falls back to "OK" rather than failing --
// a wrong reason phrase is a cosmetic bug, a failed request is not.
fn status_text_of(status: i32) -> str {
    if status == 200 {
        return "OK";
    }
    if status == 201 {
        return "Created";
    }
    if status == 204 {
        return "No Content";
    }
    if status == 404 {
        return "Not Found";
    }
    return "OK";
}

// A header field as it may be written: CR and LF become spaces. A CR or
// LF inside a field would end the header line early and let whatever
// follows become a header of its own or the start of the body (response
// splitting), and a handler that echoes request data into a header --
// a redirect target, a filename, an id -- would hand that to the client.
// Go's net/http applies the same rule. A clean field is returned as it
// is: two scans, no allocation.
fn field_clean(s: str) -> bool {
    return !strings.contains(s, "\r") && !strings.contains(s, "\n");
}

pub fn clean_field(s: str) -> str {
    if field_clean(s) {
        return s;
    }
    return strings.replace(strings.replace(s, "\r", " "), "\n", " ");
}

// `r`, or when any field it will write holds a CR or LF, a copy with
// those fields cleaned. The caller's Response is never changed: it may
// be shared between requests.
fn clean_response(r: Response) -> Response {
    let dirty = !field_clean(r.status_text) || !field_clean(r.content_type) ||
                !field_clean(r.location);
    for line in r.extra {
        if !field_clean(line) {
            dirty = true;
        }
    }
    if !dirty {
        return r;
    }
    let extra: [str] = [];
    for line in r.extra {
        push(extra, clean_field(line));
    }
    return Response {
        status: r.status,
        status_text: clean_field(r.status_text),
        content_type: clean_field(r.content_type),
        location: clean_field(r.location),
        extra: extra,
        body: r.body
    };
}

pub fn write(c: &mut link, r0: Response, a: &mut arena, deadline: until) -> result[int, fault] {
    return write_framed(c, r0, a, deadline, true);
}

// The answer to a HEAD request: the head `write` would send for `r0` --
// Content-Length the length of its body -- and no body (RFC 9110 9.3.2:
// HEAD's Content-Length is the one GET would carry). Give it the
// response GET would produce, body and all.
pub fn write_head(c: &mut link, r0: Response, a: &mut arena, deadline: until) -> result[int, fault] {
    return write_framed(c, r0, a, deadline, false);
}

fn write_framed(c: &mut link, r0: Response, a: &mut arena, deadline: until,
                send_body: bool) -> result[int, fault] {
    let r = clean_response(r0);
    if is_fast_response(r) {
        let ct = fast_content_type(r);
        let conn = fast_conn(r);
        let probe = a.wire(0);
        let need = emit_into(probe, r.status, r.status_text, ct, r.body, conn, send_body);
        if need > a.left() {
            return c.send_bytes(head_or_all(serialize_sized(r), r, send_body), deadline);
        }
        let w = a.wire(need);
        emit_into(w, r.status, r.status_text, ct, r.body, conn, send_body);
        return c.send(w, deadline);
    }
    // decided once for both passes: the scan is per extra line
    let add_date = !has_date_line(r);
    let probe = a.wire(0);
    let need = emit(r, probe, add_date, send_body);
    if need > a.left() {
        return c.send_bytes(head_or_all(serialize_sized(r), r, send_body), deadline);
    }
    let w = a.wire(need);
    emit(r, w, add_date, send_body);
    return c.send(w, deadline);
}

// A serialized response without its body, for a HEAD answer too big for
// the arena. A status with no content was written with no body already.
fn head_or_all(raw: bytes, r: Response, send_body: bool) -> bytes {
    if send_body || has_no_content(r.status) || len(r.body) == 0 {
        return raw;
    }
    return raw[0..len(raw) - len(r.body)];
}

// `text_response` with a BYTES body: same shape, no `to_bytes` copy.
// The hot path (zokor's JSON renderers, static bodies) already holds
// bytes; forcing them through str and back cost a full copy plus the
// literal's own allocation on every response.
pub fn text_response_bytes(status: i32, status_text: str, content_type: str,
                           body: bytes) -> Response {
    let extra: [str] = [];
    return Response {
        status: status,
        status_text: status_text,
        content_type: content_type,
        location: "",
        extra: extra,
        body: body
    };
}

pub fn text_response(status: i32, status_text: str, content_type: str,
                     body: str) -> Response {
    return text_response_bytes(status, status_text, content_type,
                               to_bytes(body));
}

pub fn ok_html(body: str) -> Response {
    return text_response(200, "OK", "text/html; charset=utf-8", body);
}

pub fn ok_css(body: str) -> Response {
    return text_response(200, "OK", "text/css; charset=utf-8", body);
}

pub fn ok_js(body: str) -> Response {
    return text_response(200, "OK", "application/javascript; charset=utf-8",
                         body);
}

pub fn ok_json(body: str) -> Response {
    return text_response(200, "OK", "application/json; charset=utf-8", body);
}

pub fn ok_text(body: str) -> Response {
    return text_response(200, "OK", "text/plain; charset=utf-8", body);
}

pub fn created_json(body: str) -> Response {
    return text_response(201, "Created", "application/json; charset=utf-8",
                         body);
}

pub fn bad_request(msg: str) -> Response {
    return bad_request_bytes(to_bytes(msg));
}

// `bad_request` with a BYTES message: same envelope, no `to_bytes`
// round-trip. The message still rides inside a JSON string, so it is
// escaped the same way -- see `escape_json_into` below.
pub fn bad_request_bytes(msg: bytes) -> Response {
    let bb = builder.new_bytes();
    bb.write_str("{\"error\":\"");
    escape_json_into(bb, msg);
    bb.write_str("\"}");
    return text_response_bytes(400, "Bad Request",
                               "application/json; charset=utf-8", bb.finish());
}

pub fn not_found() -> Response {
    return text_response(404, "Not Found", "text/plain; charset=utf-8",
                         "not found");
}

pub fn method_not_allowed() -> Response {
    return text_response(405, "Method Not Allowed",
                         "text/plain; charset=utf-8", "method not allowed");
}

// ---- range requests (RFC 9110 14) ------------------------------------------

// One satisfiable byte range, both ends included.
pub struct ByteRange {
    start: int,
    end: int,
}

// The ranges a Range header asks for, out of a resource of `size` bytes:
// "bytes=0-499", "bytes=500-", "bytes=-500" (the last 500), or several
// separated by commas. Ranges past the end are clipped; ranges that
// cannot be satisfied are dropped.
//   ok([])       no Range header worth honouring: send the whole thing (200)
//   ok(ranges)   send 206 with these
//   err(...)     every range unsatisfiable: send 416 with
//                Content-Range: bytes */size
// A malformed header is treated as absent (ok([])), as RFC 9110 lets a
// server ignore it. More than 16 ranges are refused as absent too: many
// small overlapping ranges are a known amplification trick.
pub fn parse_range(header: str, size: int) -> result[[ByteRange], str] {
    let none_wanted: [ByteRange] = [];
    let h = strings.trim(header);
    if !strings.has_prefix(h, "bytes=") || size < 0 {
        return ok(none_wanted);
    }
    let specs = strings.split(strings.slice(h, 6, len(h)), ",");
    if len(specs) > 16 {
        return ok(none_wanted);
    }
    let out: [ByteRange] = [];
    let any_valid = false;
    for raw in specs {
        let s = strings.trim(raw);
        let dash = strings.find(s, "-");
        if dash < 0 { return ok(none_wanted); }
        let a = strings.trim(strings.slice(s, 0, dash));
        let b = strings.trim(strings.slice(s, dash + 1, len(s)));
        if len(a) == 0 {
            // suffix: the last b bytes
            let n = range_num(b);
            if n < 0 { return ok(none_wanted); }
            any_valid = true;
            if n == 0 || size == 0 { continue; }
            let start = size - n;
            if start < 0 { start = 0; }
            push(out, ByteRange { start: start, end: size - 1 });
            continue;
        }
        let first = range_num(a);
        if first < 0 { return ok(none_wanted); }
        let last = size - 1;
        if len(b) > 0 {
            last = range_num(b);
            if last < 0 || last < first { return ok(none_wanted); }
            if last > size - 1 { last = size - 1; }
        }
        any_valid = true;
        if first >= size { continue; }
        push(out, ByteRange { start: first, end: last });
    }
    if any_valid && len(out) == 0 {
        return err("range not satisfiable");
    }
    return ok(out);
}

// The Content-Range value for one range of a size-byte resource:
// "bytes 0-499/1234".
pub fn content_range(r: ByteRange, size: int) -> str {
    return "bytes " + to_str(r.start) + "-" + to_str(r.end) + "/" + to_str(size);
}

// A digit string as a non-negative int; -1 if it is not one (or would
// overflow).
fn range_num(s: str) -> int {
    let b = to_bytes(s);
    if len(b) == 0 || len(b) > 18 { return -1; }
    let v = 0;
    for i in 0..len(b) {
        let c = b[i] as int;
        if c < 48 || c > 57 { return -1; }
        v = v * 10 + (c - 48);
    }
    return v;
}
