import "net";
import "time";
import "strings";
import "compress";
import "http2";
import "proc";
import "encoding";

// HTTP/1.1 client.
//
// The mirror of `http`: that package parses a REQUEST and serialises a
// RESPONSE, which is what a server does. This one serialises a request
// and parses a response. They are separate packages rather than one
// because `http` imports only `byteutil`, while a client necessarily
// imports `net` -- and for a TLS request that drags -lssl/-lcrypto onto
// the link line of every program that merely wanted to serve HTTP.
//
// The connection is addressed by a Transport -- an fd for http, an SSL
// handle for https -- and not by a `link`, for the same reason
// http2/conn.sl gives: `link` is move-only, and a redirect chain has to
// hand the connection through several frames.
//
// Two ways in. httpc.get / post / head / send are one-shot: a fresh
// connection per request, closed afterwards. A Client (new_client) keeps
// idle connections and reuses them. They are ONE code path -- the
// one-shot functions are a client that keeps nothing -- so framing,
// redirects, decompression and every security rule below cannot drift
// between the two.
//
// WHAT THIS DOES NOT DO, deliberately: no multipart bodies, no
// public-suffix list for cookies (see there).

// ---- limits ----------------------------------------------------------
//
// A client talks to servers it does not control, so every buffer it
// fills on their say-so needs a ceiling. Without these a hostile (or
// merely broken) server can make a slang program allocate until the OS
// kills it, which is a denial of service that arrives through an
// ordinary API call.

let MAX_HEAD = 65536;         // status line + all headers
let MAX_BODY = 33554432;      // 32 MiB
let MAX_CHUNK_LINE = 64;      // a chunk size line, generously
let READ_CHUNK = 65536;

pub gc struct Url {
    scheme: str,      // "http" or "https"
    host: str,        // no brackets, even for IPv6
    port: int,
    path: str,        // path + query, ready to put in the request line
}

pub gc struct Request {
    method: str,
    url: str,
    headers: map[str]str,
    body: bytes,
    // 0 disables following entirely. The default from new_request is 5,
    // which is what curl and every browser use.
    max_redirects: int,
    // A PEM bundle to verify the server against, or "" for the system
    // trust store. Present because the usual reason a server program
    // makes an outbound HTTPS call is to reach another service inside
    // the same organisation, and those are routinely signed by a
    // private CA the system store has never heard of. Verification is
    // NOT optional either way -- there is no field that turns it off.
    ca_path: str,
    // Optional streaming request body. When set, chunked transfer encoding is
    // used on HTTP/1.1 if `content_length < 0`, or fixed Content-Length if
    // `content_length >= 0`.
    body_stream: opt[chan[bytes]],
    content_length: int,
}

pub gc struct Response {
    status: int,
    status_text: str,
    proto: str,
    headers: map[str]str,
    body: bytes,
    // The URL this body actually came from. After a redirect chain that
    // is NOT the URL the caller asked for, and a caller resolving
    // relative links in the body needs the one that answered.
    url: str,
    // Every Set-Cookie line, one entry each. headers["set-cookie"] is
    // NOT a reliable substitute: repeated headers are joined with ", ",
    // and a cookie's Expires date contains a comma ("Wed, 21 Oct 2037"),
    // so two joined Set-Cookie lines cannot be split apart again. RFC
    // 9110 exempts Set-Cookie from joining for exactly that reason.
    set_cookies: [str],
}

gc struct HostPort {
    host: str,
    port: int,
}

// Parse `host`, `[ipv6]`, `host:port` or `[ipv6]:port`. Unwraps IPv6 brackets.
fn parse_host_port(authority: str, default_port: int, what: str, full: str)
        -> result[HostPort, str] {
    if authority == "" {
        return err(what + " has no host: " + full);
    }
    let host = authority;
    let port = default_port;
    if strings.has_prefix(authority, "[") {
        let close = strings.find(authority, "]");
        if close < 0 {
            return err("unterminated IPv6 literal in " + what + ": " + full);
        }
        host = strings.slice(authority, 1, close);
        let tail = strings.slice(authority, close + 1, len(authority));
        if tail != "" {
            if !strings.has_prefix(tail, ":") {
                return err("junk after IPv6 literal in " + what + ": " + full);
            }
            let pr = to_int(strings.slice(tail, 1, len(tail)));
            guard let p = pr else let e = err_of(pr) {
                return err("bad port in " + what + ": " + e);
            }
            port = p;
        }
    } else {
        let colon = strings.rfind(authority, ":");
        if colon >= 0 {
            let pr = to_int(strings.slice(authority, colon + 1,
                                          len(authority)));
            guard let p = pr else let e = err_of(pr) {
                return err("bad port in " + what + ": " + e);
            }
            port = p;
            host = strings.slice(authority, 0, colon);
        }
    }
    if host == "" {
        return err(what + " has no host: " + full);
    }
    if port <= 0 || port > 65535 {
        return err("port out of range in " + what + ": " + full);
    }
    return ok(HostPort { host: host, port: port });
}

// ---- URL parsing -----------------------------------------------------

fn is_digit(b: int) -> bool {
    return b >= 48 && b <= 57;
}

// The authority ends at the first '/', '?' or '#'. Returns len(s) when
// the URL is bare ("http://example.com").
fn authority_end(s: str) -> int {
    let b = to_bytes(s);
    let i = 0;
    while i < len(b) {
        if b[i] == 47 || b[i] == 63 || b[i] == 35 {
            return i;
        }
        i = i + 1;
    }
    return len(b);
}

pub fn parse_url(u: str) -> result[Url, str] {
    let low = strings.to_lower(u);
    let scheme = "";
    let after = 0;
    if strings.has_prefix(low, "http://") {
        scheme = "http";
        after = 7;
    } else if strings.has_prefix(low, "https://") {
        scheme = "https";
        after = 8;
    } else {
        return err("url must begin with http:// or https://: " + u);
    }
    let def_port = default_port_for(scheme);

    let rest = strings.slice(u, after, len(u));
    let aend = authority_end(rest);
    let authority = strings.slice(rest, 0, aend);
    let path = strings.slice(rest, aend, len(rest));
    if path == "" {
        path = "/";
    }
    if authority == "" {
        return err("url has no host: " + u);
    }

    // Credentials in the authority are refused rather than dropped.
    // Dropping them silently sends an unauthenticated request that
    // comes back 401, and the cause is invisible at the call site.
    if strings.contains(authority, "@") {
        return err("credentials in the url are not supported; set an " +
                   "Authorization header instead (encoding.base64_encode " +
                   "builds a Basic one): " + u);
    }

    let hpr = parse_host_port(authority, def_port, "url", u);
    guard let hp = hpr else let e = err_of(hpr) {
        return err(e);
    }
    return ok(Url { scheme: scheme, host: hp.host, port: hp.port, path: path });
}

fn default_port_for(scheme: str) -> int {
    if scheme == "https" {
        return 443;
    }
    return 80;
}

// The origin, for comparing two URLs across a redirect. Scheme and port
// are part of it: https->http on the same host is a downgrade, and
// credentials must not survive it.
fn origin_of(u: Url) -> str {
    return u.scheme + "://" + u.host + ":" + to_str(u.port);
}

// ---- proxy resolution & tunneling ------------------------------------

let PROXY_ENV = 0;
let PROXY_NONE = 1;
let PROXY_EXPLICIT = 2;

gc struct ProxySpec {
    active: bool,
    scheme: str,
    host: str,
    port: int,
    auth: str,   // "Basic <b64>" or ""
    key: str,    // pool isolation key (does not expose plaintext credentials)
}

fn no_proxy() -> ProxySpec {
    return ProxySpec { active: false, scheme: "", host: "", port: 0,
                       auth: "", key: "direct" };
}

fn bracketed_host(host: str) -> str {
    if strings.contains(host, ":") {
        return "[" + host + "]";
    }
    return host;
}

fn parse_proxy_url(raw: str) -> result[ProxySpec, str] {
    let trimmed = strings.trim(raw);
    if trimmed == "" {
        return ok(no_proxy());
    }
    let low = strings.to_lower(trimmed);
    let scheme = "";
    let after = 0;
    if strings.has_prefix(low, "http://") {
        scheme = "http";
        after = 7;
    } else if strings.has_prefix(low, "https://") {
        scheme = "https";
        after = 8;
    } else {
        return err("proxy url must begin with http:// or https://: " + trimmed);
    }
    let rest = strings.slice(trimmed, after, len(trimmed));
    let aend = authority_end(rest);
    let authority = strings.slice(rest, 0, aend);
    let tail = strings.slice(rest, aend, len(rest));
    if tail != "" && tail != "/" {
        return err("proxy url must not carry a path: " + trimmed);
    }

    let auth = "";
    let hostport = authority;
    let at = strings.rfind(authority, "@");
    if at >= 0 {
        let userinfo = strings.slice(authority, 0, at);
        hostport = strings.slice(authority, at + 1, len(authority));
        let col = strings.find(userinfo, ":");
        let raw_user = userinfo;
        let raw_pass = "";
        if col >= 0 {
            raw_user = strings.slice(userinfo, 0, col);
            raw_pass = strings.slice(userinfo, col + 1, len(userinfo));
        }
        let ud = encoding.url_decode(raw_user);
        guard let user = ud else let e = err_of(ud) {
            return err("bad proxy username: " + e);
        }
        let pd = encoding.url_decode(raw_pass);
        guard let pass = pd else let e = err_of(pd) {
            return err("bad proxy password: " + e);
        }
        if strings.contains(user, "\r") || strings.contains(user, "\n") ||
           strings.contains(pass, "\r") || strings.contains(pass, "\n") {
            return err("proxy credentials contain CR or LF");
        }
        auth = "Basic " + encoding.base64_encode(to_bytes(user + ":" + pass));
    }

    let hpr = parse_host_port(hostport, default_port_for(scheme), "proxy url", trimmed);
    guard let hp = hpr else let e = err_of(hpr) {
        return err(e);
    }
    let key = scheme + "://" + strings.to_lower(hp.host) + ":" + to_str(hp.port) + "|" + auth;
    return ok(ProxySpec {
        active: true, scheme: scheme, host: hp.host, port: hp.port,
        auth: auth, key: key
    });
}

fn no_proxy_matches(host: str, port: int, list_str: str) -> bool {
    if list_str == "" {
        return false;
    }
    let h = strings.to_lower(host);
    if strings.has_prefix(h, "[") && strings.has_suffix(h, "]") {
        h = strings.slice(h, 1, len(h) - 1);
    }
    let parts = strings.split(list_str, ",");
    for raw in parts {
        let rule = strings.to_lower(strings.trim(raw));
        if rule == "" {
            continue;
        }
        if rule == "*" {
            return true;
        }
        let rule_host = rule;
        let rule_port = 0;
        if strings.has_prefix(rule, "[") {
            let close = strings.find(rule, "]");
            if close < 0 {
                continue;
            }
            rule_host = strings.slice(rule, 1, close);
            let tail = strings.slice(rule, close + 1, len(rule));
            if strings.has_prefix(tail, ":") {
                let pr = to_int(strings.slice(tail, 1, len(tail)));
                guard let p = pr else { continue; }
                rule_port = p;
            } else if tail != "" {
                continue;
            }
        } else {
            let first_c = strings.find(rule, ":");
            let last_c = strings.rfind(rule, ":");
            if first_c >= 0 && first_c == last_c {
                let pr = to_int(strings.slice(rule, first_c + 1, len(rule)));
                guard let p = pr else { continue; }
                rule_port = p;
                rule_host = strings.slice(rule, 0, first_c);
            }
        }
        if rule_port > 0 && rule_port != port {
            continue;
        }
        if strings.has_prefix(rule_host, ".") {
            rule_host = strings.slice(rule_host, 1, len(rule_host));
        }
        if rule_host == "" {
            continue;
        }
        if h == rule_host {
            return true;
        }
        if !is_ip_host(h) && strings.has_suffix(h, "." + rule_host) {
            return true;
        }
    }
    return false;
}

fn env_first(a: str, b: str) -> str {
    if let v = proc.getenv(a) {
        if strings.trim(v) != "" {
            return v;
        }
    }
    if let v2 = proc.getenv(b) {
        if strings.trim(v2) != "" {
            return v2;
        }
    }
    return "";
}

fn resolve_proxy(c: Client, u: Url) -> result[ProxySpec, str] {
    // set_proxy, set_no_proxy and disable_proxy may run in another task.
    mutex_lock(c.lock);
    let mode = c.proxy_mode;
    let np = c.no_proxy;
    let explicit = c.proxy_url;
    mutex_unlock(c.lock);
    if mode == PROXY_NONE {
        return ok(no_proxy());
    }
    if np == "" && mode == PROXY_ENV {
        np = env_first("no_proxy", "NO_PROXY");
    }
    if np != "" && no_proxy_matches(u.host, u.port, np) {
        return ok(no_proxy());
    }
    let raw = "";
    if mode == PROXY_EXPLICIT {
        raw = explicit;
    } else if u.scheme == "http" {
        raw = env_first("http_proxy", "HTTP_PROXY");
    } else {
        raw = env_first("https_proxy", "HTTPS_PROXY");
    }
    if raw == "" {
        return ok(no_proxy());
    }
    return parse_proxy_url(raw);
}

// ---- transport -------------------------------------------------------

gc struct Transport {
    fd: i32,        // the socket; 0 and unused when ssl is set
    ssl: rawptr,    // nullptr for cleartext
}

gc struct Dialed {
    t: Transport,
    is_h2: bool,
}

fn tr_send(t: Transport, b: bytes, u: until) -> result[i32, str] {
    if t.ssl == nullptr {
        return net.send_until(t.fd, b, u);
    }
    return net.tls_send_until(t.ssl, b, u);
}

fn tr_recv(t: Transport, max: int, u: until) -> result[bytes, str] {
    if t.ssl == nullptr {
        return net.recv_until(t.fd, max, u);
    }
    return net.tls_recv_until(t.ssl, max, u);
}

fn tr_close(t: Transport) {
    if t.ssl == nullptr {
        net.close(t.fd);
        return;
    }
    net.tls_close(t.ssl);
}

fn connect_tls_direct(host: str, port: int, ca_path: str, offer_h2: bool,
                      deadline: until) -> result[Dialed, str] {
    let cr = net.tls_client_ctx(ca_path);
    guard let ctx = cr else let e = err_of(cr) {
        return err("tls context: " + e);
    }
    if offer_h2 {
        let ar = net.tls_ctx_alpn(ctx, "h2,http/1.1");
        guard let _a = ar else let e = err_of(ar) {
            net.tls_ctx_free(ctx);
            return err("tls alpn: " + e);
        }
    }
    let tr = net.tls_dial_until(host, port, ctx, deadline);
    // The connection holds its own reference to the context; this one
    // was made for it alone.
    net.tls_ctx_free(ctx);
    guard let ssl = tr else let e = err_of(tr) {
        return err("tls dial " + host + ": " + e);
    }
    let is_h2 = offer_h2 && http2.alpn_is_h2(net.tls_alpn(ssl));
    return ok(Dialed { t: Transport { fd: 0, ssl: ssl }, is_h2: is_h2 });
}

fn connect_tunnel(proxy: ProxySpec, u: Url, ca_path: str, offer_h2: bool,
                  deadline: until) -> result[Dialed, str] {
    if proxy.scheme == "https" {
        return err("https proxy for https targets is not supported");
    }
    let dr = net.dial_until(proxy.host, proxy.port, deadline);
    guard let fd = dr else let e = err_of(dr) {
        return err("proxy dial " + proxy.host + ": " + e);
    }
    let target_auth = bracketed_host(u.host) + ":" + to_str(u.port);
    let head = "CONNECT " + target_auth + " HTTP/1.1\r\n" +
               "Host: " + target_auth + "\r\n";
    if proxy.auth != "" {
        head = head + "Proxy-Authorization: " + proxy.auth + "\r\n";
    }
    head = head + "\r\n";
    let pt = Transport { fd: fd, ssl: nullptr };
    let sr = tr_send(pt, to_bytes(head), deadline);
    guard let _s = sr else let e = err_of(sr) {
        net.close(fd);
        return err("proxy CONNECT send: " + e);
    }
    let r = Reader { t: pt, buf: b"", eof: false, got_any: false,
                     http11: false };
    let hr = read_response_head(r, deadline);
    guard let resp = hr else let e = err_of(hr) {
        net.close(fd);
        return err("proxy CONNECT response: " + e);
    }
    if resp.status < 200 || resp.status >= 300 {
        net.close(fd);
        return err("proxy CONNECT failed: HTTP " + to_str(resp.status));
    }
    if len(r.buf) > 0 {
        net.close(fd);
        return err("proxy sent unexpected trailing data after CONNECT");
    }
    let cr = net.tls_client_ctx(ca_path);
    guard let ctx = cr else let e = err_of(cr) {
        net.close(fd);
        return err("tls context: " + e);
    }
    if offer_h2 {
        let ar = net.tls_ctx_alpn(ctx, "h2,http/1.1");
        guard let _a = ar else let e = err_of(ar) {
            net.tls_ctx_free(ctx);
            net.close(fd);
            return err("tls alpn: " + e);
        }
    }
    let ur = net.tls_upgrade_until(fd, u.host, ctx, deadline);
    net.tls_ctx_free(ctx);
    guard let ssl = ur else let e = err_of(ur) {
        net.close(fd);
        return err("tls upgrade via proxy: " + e);
    }
    let is_h2 = offer_h2 && http2.alpn_is_h2(net.tls_alpn(ssl));
    return ok(Dialed { t: Transport { fd: 0, ssl: ssl }, is_h2: is_h2 });
}

fn connect_with_proxy(u: Url, proxy: ProxySpec, ca_path: str, offer_h2: bool,
                      deadline: until) -> result[Dialed, str] {
    if !proxy.active {
        if u.scheme == "http" {
            let dr = net.dial_until(u.host, u.port, deadline);
            guard let fd = dr else let e = err_of(dr) {
                return err("dial " + u.host + ": " + e);
            }
            return ok(Dialed { t: Transport { fd: fd, ssl: nullptr }, is_h2: false });
        }
        return connect_tls_direct(u.host, u.port, ca_path, offer_h2, deadline);
    }
    if u.scheme == "http" {
        if proxy.scheme == "http" {
            let dr = net.dial_until(proxy.host, proxy.port, deadline);
            guard let fd = dr else let e = err_of(dr) {
                return err("proxy dial " + proxy.host + ": " + e);
            }
            return ok(Dialed { t: Transport { fd: fd, ssl: nullptr }, is_h2: false });
        }
        return connect_tls_direct(proxy.host, proxy.port, ca_path, false, deadline);
    }
    return connect_tunnel(proxy, u, ca_path, offer_h2, deadline);
}

// ---- request serialisation -------------------------------------------

fn host_header(u: Url) -> str {
    // The default port is omitted: RFC 9110 says the two forms are
    // equivalent, but virtual-host routing on real servers is done by
    // string match, and "example.com:443" misses.
    let host = u.host;
    if strings.contains(host, ":") {
        host = "[" + host + "]";    // IPv6 literal, re-bracketed
    }
    if u.scheme == "http" && u.port == 80 {
        return host;
    }
    if u.scheme == "https" && u.port == 443 {
        return host;
    }
    return host + ":" + to_str(u.port);
}

// Header names a caller may not set, because this function owns them
// and a duplicate would either be ignored or -- for Content-Length --
// be a request-smuggling vector.
fn is_reserved(name: str) -> bool {
    return name == "host" || name == "content-length" ||
           name == "connection" || name == "transfer-encoding";
}

fn request_target(u: Url, http_proxy_active: bool) -> str {
    let p = clean_target(u.path);
    if http_proxy_active && u.scheme == "http" {
        return u.scheme + "://" + clean_field(host_header(u)) + p;
    }
    return p;
}

fn serialize_head(method: str, u: Url, headers: map[str]str,
                  content_length: int, chunked: bool, keep_alive: bool,
                  proxy: ProxySpec) -> bytes {
    let via_http_proxy = proxy.active && u.scheme == "http";
    let head = clean_field(method) + " " + request_target(u, via_http_proxy) + " HTTP/1.1\r\n";
    head = head + "Host: " + clean_field(host_header(u)) + "\r\n";
    // A client that will not keep the connection says so. The server
    // can then close as soon as it has answered instead of holding an
    // idle socket open for a reuse that is never coming. Keep-alive is
    // HTTP/1.1's default, so the pooled case sends nothing.
    if !keep_alive {
        head = head + "Connection: close\r\n";
    }
    if chunked {
        head = head + "Transfer-Encoding: chunked\r\n";
    } else if content_length >= 0 {
        head = head + "Content-Length: " + to_str(content_length) + "\r\n";
    }
    if via_http_proxy && proxy.auth != "" && !caller_set(headers, "proxy-authorization") {
        head = head + "Proxy-Authorization: " + clean_field(proxy.auth) + "\r\n";
    }
    for k, v in headers {
        if !is_reserved(strings.to_lower(k)) {
            head = head + clean_field(k) + ": " + clean_field(v) + "\r\n";
        }
    }
    head = head + "\r\n";
    return to_bytes(head);
}

fn hex_str(n: int) -> str {
    if n == 0 {
        return "0";
    }
    let digits = "0123456789abcdef";
    let out = "";
    let v = n;
    while v > 0 {
        let d = v % 16;
        out = strings.slice(digits, d, d + 1) + out;
        v = v / 16;
    }
    return out;
}

fn send_h1_request(t: Transport, method: str, u: Url, headers: map[str]str,
                   body: bytes, body_stream: opt[chan[bytes]],
                   content_length: int, keep_alive: bool,
                   proxy: ProxySpec, deadline: until) -> result[bool, str] {
    if let ch = body_stream {
        let chunked = content_length < 0;
        let head = serialize_head(method, u, headers, content_length,
                                  chunked, keep_alive, proxy);
        let sr = tr_send(t, head, deadline);
        guard let _n = sr else let e = err_of(sr) {
            return err(e);
        }
        let sent = 0;
        while true {
            let item = chan_recv(ch);
            guard let chunk = item else {
                break;
            }
            if len(chunk) == 0 {
                continue;
            }
            if chunked {
                let frame = to_bytes(hex_str(len(chunk)) + "\r\n") + chunk + b"\r\n";
                let csr = tr_send(t, frame, deadline);
                guard let _cn = csr else let e = err_of(csr) {
                    return err(e);
                }
            } else {
                if sent + len(chunk) > content_length {
                    return err("streaming body exceeded declared Content-Length");
                }
                let csr = tr_send(t, chunk, deadline);
                guard let _cn = csr else let e = err_of(csr) {
                    return err(e);
                }
                sent = sent + len(chunk);
            }
        }
        if chunked {
            let er = tr_send(t, b"0\r\n\r\n", deadline);
            guard let _en = er else let e = err_of(er) {
                return err(e);
            }
        } else if sent != content_length {
            return err("streaming body shorter than declared Content-Length");
        }
        return ok(true);
    }
    let head = serialize_head(method, u, headers, len(body), false, keep_alive, proxy);
    let raw = head + body;
    let sr = tr_send(t, raw, deadline);
    guard let _n = sr else let e = err_of(sr) {
        return err(e);
    }
    return ok(true);
}

// A request field as it may be written: CR and LF become spaces, so a
// value taken from user input cannot end its line and add a header of
// its own to the request (header injection). A clean field is returned
// as it is.
fn clean_field(s: str) -> str {
    if !strings.contains(s, "\r") && !strings.contains(s, "\n") {
        return s;
    }
    return strings.replace(strings.replace(s, "\r", " "), "\n", " ");
}

// The request target as it may be written: CR, LF, space and tab
// percent-encoded, so the request line stays three tokens on one line.
fn clean_target(p: str) -> str {
    if !strings.contains(p, "\r") && !strings.contains(p, "\n") &&
       !strings.contains(p, " ") && !strings.contains(p, "\t") {
        return p;
    }
    return strings.replace(strings.replace(strings.replace(strings.replace(p,
        "\r", "%0D"), "\n", "%0A"), " ", "%20"), "\t", "%09");
}

fn serialize(method: str, u: Url, headers: map[str]str,
             body: bytes, keep_alive: bool) -> bytes {
    let head = clean_field(method) + " " + clean_target(u.path) + " HTTP/1.1\r\n";
    head = head + "Host: " + clean_field(host_header(u)) + "\r\n";
    // A client that will not keep the connection says so. The server
    // can then close as soon as it has answered instead of holding an
    // idle socket open for a reuse that is never coming. Keep-alive is
    // HTTP/1.1's default, so the pooled case sends nothing.
    if !keep_alive {
        head = head + "Connection: close\r\n";
    }
    head = head + "Content-Length: " + to_str(len(body)) + "\r\n";

    for k, v in headers {
        if !is_reserved(strings.to_lower(k)) {
            head = head + clean_field(k) + ": " + clean_field(v) + "\r\n";
        }
    }
    head = head + "\r\n";
    return to_bytes(head) + body;
}

// ---- response parsing ------------------------------------------------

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

fn find_head_end(b: bytes, from: int) -> int {
    let i = from;
    while i + 3 < len(b) {
        if b[i] == 13 && b[i + 1] == 10 && b[i + 2] == 13 && b[i + 3] == 10 {
            return i;
        }
        i = i + 1;
    }
    return -1;
}

fn trim_ows(s: str) -> str {
    return strings.trim(s);
}

// "HTTP/1.1 200 OK". The reason phrase is optional (RFC 9112 allows it
// to be empty) and is not required to be anything in particular, so
// only the version and the three-digit code are validated.
fn parse_status(line: str) -> result[Response, str] {
    if !strings.has_prefix(line, "HTTP/1.") {
        return err("not an HTTP/1.x response: " + line);
    }
    let sp = strings.find(line, " ");
    if sp < 0 {
        return err("malformed status line: " + line);
    }
    let rest = strings.slice(line, sp + 1, len(line));
    let sp2 = strings.find(rest, " ");
    let code_s = rest;
    let reason = "";
    if sp2 >= 0 {
        code_s = strings.slice(rest, 0, sp2);
        reason = strings.slice(rest, sp2 + 1, len(rest));
    }
    if len(code_s) != 3 {
        return err("malformed status code: " + line);
    }
    let cr = to_int(code_s);
    guard let code = cr else {
        return err("malformed status code: " + line);
    }
    let h: map[str]str = {};
    let sc: [str] = [];
    let proto = "HTTP/1.0";
    if strings.has_prefix(line, "HTTP/1.1 ") {
        proto = "HTTP/1.1";
    }
    return ok(Response { status: code, status_text: reason, proto: proto,
                         headers: h, body: b"", url: "", set_cookies: sc });
}

fn parse_headers(raw: bytes, start: int, stop: int, resp: Response)
        -> result[map[str]str, str] {
    let headers: map[str]str = {};
    let i = start;
    while i < stop {
        let eol = find_crlf(raw, i);
        if eol < 0 || eol > stop {
            return err("malformed header");
        }
        if eol == i {
            break;
        }
        // A leading space means an obs-fold continuation. RFC 9112
        // removed it, and accepting it is a smuggling vector, so it is
        // refused rather than joined.
        if raw[i] == 32 || raw[i] == 9 {
            return err("obsolete line folding in a header");
        }
        let line = to_str(raw[i..eol]);
        let colon = strings.find(line, ":");
        if colon <= 0 {
            return err("malformed header: " + line);
        }
        let name = strings.to_lower(strings.slice(line, 0, colon));
        let value = trim_ows(strings.slice(line, colon + 1, len(line)));
        if name == "set-cookie" {
            resp.set_cookies = resp.set_cookies + [value];
        }
        // Repeats are joined with ", " per RFC 9110 section 5.3 rather
        // than overwritten. Set-Cookie is the exception that rule itself
        // names -- see Response.set_cookies -- and is joined here only so
        // headers["set-cookie"] keeps its old meaning.
        if has(headers, name) {
            headers[name] = headers[name] + ", " + value;
        } else {
            headers[name] = value;
        }
        i = eol + 2;
    }
    return ok(headers);
}

pub fn header(r: Response, name: str) -> opt[str] {
    let k = strings.to_lower(name);
    if has(r.headers, k) {
        return some(r.headers[k]);
    }
    return none;
}

// ---- body reading ----------------------------------------------------

fn hex_val(b: int) -> int {
    if b >= 48 && b <= 57 { return b - 48; }
    if b >= 97 && b <= 102 { return b - 97 + 10; }
    if b >= 65 && b <= 70 { return b - 65 + 10; }
    return -1;
}

// A chunk size line is hex, optionally followed by ';' and extensions
// this client ignores. Returns -1 for anything else.
fn parse_chunk_size(s: str) -> int {
    let b = to_bytes(s);
    let i = 0;
    let n = 0;
    let any = false;
    while i < len(b) {
        if b[i] == 59 {     // ';' -- extensions start, stop here
            break;
        }
        let v = hex_val(b[i]);
        if v < 0 {
            return -1;
        }
        // Refuse rather than wrap. A size this large is a hostile
        // server, and the cap below would reject it anyway.
        if n > 268435456 {
            return -1;
        }
        n = n * 16 + v;
        any = true;
        i = i + 1;
    }
    if !any {
        return -1;
    }
    return n;
}

gc struct Reader {
    t: Transport,
    buf: bytes,       // bytes received and not yet consumed
    eof: bool,
    // Whether ANY byte of a response arrived. A pooled connection that
    // fails before the first byte most likely died while idle, which is
    // the one case where retrying on a fresh connection is sound.
    got_any: bool,
    http11: bool,
}

// Pull one chunk from the socket into `r.buf`. No total-body ceiling so
// streaming reads can consume arbitrarily large payloads.
fn fill_more(r: Reader, deadline: until) -> result[bool, str] {
    if r.eof {
        return ok(false);
    }
    let rr = tr_recv(r.t, READ_CHUNK, deadline);
    guard let got = rr else let e = err_of(rr) {
        return err("recv: " + e);
    }
    if len(got) == 0 {
        r.eof = true;
        return ok(false);
    }
    r.got_any = true;
    r.buf = r.buf + got;
    return ok(true);
}

// Pull until the reader holds at least `want` bytes, or the peer closes.
fn fill_to(r: Reader, want: int, deadline: until) -> result[bool, str] {
    while len(r.buf) < want {
        let fr = fill_more(r, deadline);
        guard let more = fr else let e = err_of(fr) {
            return err(e);
        }
        if !more {
            return ok(false);
        }
        if len(r.buf) > MAX_BODY {
            return err("response body exceeds the 32 MiB limit");
        }
    }
    return ok(true);
}

fn discard_chunk_trailers(r: Reader, deadline: until) -> result[bool, str] {
    while true {
        let te = find_crlf(r.buf, 0);
        while te < 0 {
            if len(r.buf) > MAX_HEAD {
                return err("chunked trailers exceed 64 KiB");
            }
            let fr2 = fill_more(r, deadline);
            guard let more2 = fr2 else let e = err_of(fr2) {
                return err(e);
            }
            if !more2 {
                return ok(true);   // server closed after the 0 chunk
            }
            te = find_crlf(r.buf, 0);
        }
        let done = te == 0;
        r.buf = r.buf[te + 2..];
        if done {
            return ok(true);
        }
    }
    return ok(true);
}

fn read_chunked(r: Reader, deadline: until) -> result[bytes, str] {
    let out = b"";
    while true {
        // the size line
        let eol = find_crlf(r.buf, 0);
        while eol < 0 {
            if len(r.buf) > MAX_CHUNK_LINE {
                return err("chunk size line too long");
            }
            let fr = fill_to(r, len(r.buf) + 1, deadline);
            guard let more = fr else let e = err_of(fr) {
                return err(e);
            }
            if !more {
                return err("connection closed inside a chunk header");
            }
            eol = find_crlf(r.buf, 0);
        }
        let size = parse_chunk_size(to_str(r.buf[0..eol]));
        if size < 0 {
            return err("malformed chunk size");
        }
        r.buf = r.buf[eol + 2..];

        if size == 0 {
            let dt = discard_chunk_trailers(r, deadline);
            guard let _ok = dt else let e = err_of(dt) {
                return err(e);
            }
            return ok(out);
        }

        if len(out) + size > MAX_BODY {
            return err("response body exceeds the 32 MiB limit");
        }
        let fr3 = fill_to(r, size + 2, deadline);
        guard let more3 = fr3 else let e = err_of(fr3) {
            return err(e);
        }
        if !more3 {
            return err("connection closed inside a chunk body");
        }
        out = out + r.buf[0..size];
        r.buf = r.buf[size + 2..];      // the chunk's trailing CRLF
    }
    return ok(out);
}

fn read_body(r: Reader, headers: map[str]str, status: int, method: str,
             deadline: until) -> result[bytes, str] {
    // Responses that carry no body however the headers read. A
    // Content-Length on any of these is advisory and must be ignored,
    // or the client hangs waiting for bytes that never come.
    if method == "HEAD" || status == 204 || status == 304 ||
       (status >= 100 && status < 200) {
        return ok(b"");
    }

    if has(headers, "transfer-encoding") {
        let te = strings.to_lower(headers["transfer-encoding"]);
        if strings.contains(te, "chunked") {
            return read_chunked(r, deadline);
        }
        return err("unsupported Transfer-Encoding: " + te);
    }

    if has(headers, "content-length") {
        let cr = to_int(trim_ows(headers["content-length"]));
        guard let n = cr else let e = err_of(cr) {
            return err("bad Content-Length: " + e);
        }
        if n < 0 {
            return err("negative Content-Length");
        }
        if n > MAX_BODY {
            return err("response body exceeds the 32 MiB limit");
        }
        let fr = fill_to(r, n, deadline);
        guard let more = fr else let e = err_of(fr) {
            return err(e);
        }
        if !more {
            return err("connection closed with " + to_str(n - len(r.buf)) +
                       " body bytes outstanding");
        }
        // Consume exactly n. Returning a slice and leaving the bytes in
        // the buffer was harmless when every connection closed after one
        // response; with pooling, anything left behind would be read as
        // the start of the NEXT response on this connection.
        let body = r.buf[0..n];
        r.buf = r.buf[n..];
        return ok(body);
    }

    // Neither framing header: the body runs to end of connection. That
    // leaves r.eof set, which is what keeps the connection out of the
    // pool -- a separate "close-delimited" flag was tried and removed,
    // because a control showed it could never change the outcome.
    while !r.eof {
        let fr = fill_to(r, len(r.buf) + 1, deadline);
        guard let _m = fr else let e = err_of(fr) {
            return err(e);
        }
    }
    return ok(r.buf);
}

fn read_response_head(r: Reader, deadline: until)
        -> result[Response, str] {
    let sep = find_head_end(r.buf, 0);
    while sep < 0 {
        if len(r.buf) > MAX_HEAD {
            return err("response headers exceed 64 KiB");
        }
        let fr = fill_more(r, deadline);
        guard let more = fr else let e = err_of(fr) {
            return err(e);
        }
        if !more {
            if len(r.buf) == 0 {
                return err("connection closed before any response");
            }
            return err("connection closed inside the response headers");
        }
        sep = find_head_end(r.buf, 0);
    }

    let line_end = find_crlf(r.buf, 0);
    if line_end < 0 || line_end > sep {
        return err("malformed status line");
    }
    let status_line = to_str(r.buf[0..line_end]);
    r.http11 = strings.has_prefix(status_line, "HTTP/1.1 ");
    let sr = parse_status(status_line);
    guard let resp = sr else let e = err_of(sr) {
        return err(e);
    }
    let hr = parse_headers(r.buf, line_end + 2, sep, resp);
    guard let headers = hr else let e = err_of(hr) {
        return err(e);
    }
    resp.headers = headers;
    r.buf = r.buf[sep + 4..];
    return ok(resp);
}

fn read_response(r: Reader, method: str, deadline: until)
        -> result[Response, str] {
    let hr = read_response_head(r, deadline);
    guard let resp = hr else let e = err_of(hr) {
        return err(e);
    }
    let br = read_body(r, resp.headers, resp.status, method, deadline);
    guard let body = br else let e = err_of(br) {
        return err(e);
    }
    resp.body = body;
    return ok(resp);
}

// ---- redirects -------------------------------------------------------

fn is_redirect(status: int) -> bool {
    return status == 301 || status == 302 || status == 303 ||
           status == 307 || status == 308;
}

// Resolve a Location against the URL that produced it. Absolute and
// root-relative cover essentially every real redirect; a relative path
// without a leading '/' is legal per RFC 3986 and rare enough that
// guessing at it is worse than saying so.
fn resolve_location(base: Url, loc: str) -> result[str, str] {
    let low = strings.to_lower(loc);
    if strings.has_prefix(low, "http://") || strings.has_prefix(low, "https://") {
        return ok(loc);
    }
    if strings.has_prefix(loc, "/") {
        return ok(base.scheme + "://" + host_header(base) + loc);
    }
    return err("relative Location is not supported: " + loc);
}

// 303 always becomes GET. 301 and 302 do too when the original was a
// POST -- that is what every browser and curl do, and what servers
// therefore expect, whatever the RFC's original wording said. 307 and
// 308 exist precisely to preserve the method, so they do.
fn method_after(status: int, method: str) -> str {
    if status == 307 || status == 308 {
        return method;
    }
    if method == "HEAD" {
        return "HEAD";
    }
    return "GET";
}

// ---- content decoding ------------------------------------------------
//
// The client asks for gzip and deflate ONLY when the caller did not set
// Accept-Encoding, and decodes ONLY when it asked -- Go's rule, and the
// right one. A caller who set the header wants the bytes as the server
// sent them (to proxy them, to store them compressed), and silently
// decompressing would hand back something other than what they asked
// for.

fn caller_set(headers: map[str]str, lname: str) -> bool {
    for k, _v in headers {
        if strings.to_lower(k) == lname {
            return true;
        }
    }
    return false;
}

// Decoded size is held to the same ceiling as a plain body. Without it
// the 32 MiB limit on the wire would mean nothing: a 32 MiB gzip body
// can hold tens of gigabytes.
fn decode_body(resp: Response) -> result[bool, str] {
    if !has(resp.headers, "content-encoding") {
        return ok(true);
    }
    let ce = strings.to_lower(trim_ows(resp.headers["content-encoding"]));
    if len(resp.body) == 0 || ce == "identity" || ce == "" {
        del(resp.headers, "content-encoding");
        return ok(true);
    }
    if ce == "gzip" || ce == "x-gzip" {
        let gr = compress.gunzip(resp.body, MAX_BODY);
        guard let plain = gr else let e = err_of(gr) {
            return err("gzip response: " + e);
        }
        resp.body = plain;
    } else if ce == "zstd" {
        let zr = compress.unzstd(resp.body, MAX_BODY);
        guard let plain = zr else let e = err_of(zr) {
            return err("zstd response: " + e);
        }
        resp.body = plain;
    } else if ce == "br" {
        let br = compress.unbrotli(resp.body, MAX_BODY);
        guard let plain = br else let e = err_of(br) {
            return err("br response: " + e);
        }
        resp.body = plain;
    } else if ce == "deflate" {
        // RFC 9110 says "deflate" is the zlib container. A real share of
        // servers send raw DEFLATE under that name anyway, so the zlib
        // reading is tried first and raw is the fallback, rather than
        // failing a response the server clearly meant to be readable.
        let zr = compress.inflate(resp.body, MAX_BODY);
        guard let zplain = zr else {
            let rr = compress.inflate_raw(resp.body, MAX_BODY);
            guard let rplain = rr else let e = err_of(rr) {
                return err("deflate response: " + e);
            }
            resp.body = rplain;
            del(resp.headers, "content-encoding");
            del(resp.headers, "content-length");
            return ok(true);
        }
        resp.body = zplain;
    } else {
        // An encoding we did not ask for and cannot read. The header is
        // left in place, so this is visible rather than silent: the
        // caller sees exactly what arrived and what it is encoded with.
        return ok(true);
    }
    // Both describe the bytes that crossed the wire, not the body now
    // in hand, so keeping them would be a lie about the Response.
    del(resp.headers, "content-encoding");
    del(resp.headers, "content-length");
    return ok(true);
}

// ---- the connection pool ---------------------------------------------

gc struct Idle {
    key: str,
    t: Transport,
    since: duration,  // time.mono() when it went idle
}

gc struct Lease {
    found: bool,
    t: Transport,
}

gc struct H2Entry {
    id: int,
    key: str,
    h2: http2.Client,
}

gc struct H2Lease {
    found: bool,
    id: int,
    h2: http2.Client,
}

fn no_h2_client() -> http2.Client {
    let t = Transport { fd: 0, ssl: nullptr };
    let wch: chan[http2.WMsg] = make_chan(1);
    let wd: chan[bool] = make_chan(1);
    let rd: chan[bool] = make_chan(1);
    chan_close(wch);
    chan_close(wd);
    chan_close(rd);
    return http2.Client {
        cn: http2.conn_new(), r: http2.reader_new(), t: http2.transport_fd(0),
        wch: wch, lim: http2.default_limits(), lock: make_mutex(),
        send_lock: make_mutex(), stopping: true, writer_done: wd,
        reader_done: rd, calls: {}, slots: http2.gate(1), max_streams: 0,
        closed: true, wch_closed: true, failure: "uninitialized"
    };
}

// Bounds the pool across ALL hosts, so a client that talks to many
// origins cannot accumulate file descriptors without limit.
let MAX_IDLE_TOTAL = 64;

pub gc struct Client {
    // Idle connections kept per origin. 0 keeps none, which is exactly
    // what the one-shot httpc.get and friends are.
    max_idle_per_host: int,
    // Nanoseconds an idle connection may wait before it is closed rather
    // than reused.
    idle_timeout: int,
    idle: [Idle],
    h2_pool: [H2Entry],
    h2_seq: int,
    enable_http2: bool,
    proxy_mode: int,
    proxy_url: str,
    no_proxy: str,
    lock: mutex,
    // How many connections were opened, and how many requests rode an
    // existing one. Kept because "the pool works" is otherwise a claim
    // nothing can check.
    dials: int,
    reuses: int,
    // Cookie jar. OFF unless enable_cookies is called -- see there.
    cookies_on: bool,
    jar: [Cookie],
    cookie_seq: int,
}

pub fn new_client() -> Client {
    let none_idle: [Idle] = [];
    let none_h2: [H2Entry] = [];
    let no_cookies: [Cookie] = [];
    return Client { max_idle_per_host: 4, idle_timeout: 30000000000,
                    idle: none_idle, h2_pool: none_h2, h2_seq: 1,
                    enable_http2: true, proxy_mode: PROXY_ENV,
                    proxy_url: "", no_proxy: "", lock: make_mutex(),
                    dials: 0, reuses: 0, cookies_on: false, jar: no_cookies,
                    cookie_seq: 0 };
}

pub fn enable_http2(c: Client) {
    mutex_lock(c.lock);
    c.enable_http2 = true;
    mutex_unlock(c.lock);
}

pub fn disable_http2(c: Client) {
    mutex_lock(c.lock);
    c.enable_http2 = false;
    mutex_unlock(c.lock);
}

pub fn set_proxy(c: Client, proxy_url: str) {
    let trimmed = strings.trim(proxy_url);
    mutex_lock(c.lock);
    if trimmed == "" {
        c.proxy_mode = PROXY_NONE;
        c.proxy_url = "";
    } else {
        c.proxy_mode = PROXY_EXPLICIT;
        c.proxy_url = trimmed;
    }
    mutex_unlock(c.lock);
}

pub fn set_no_proxy(c: Client, no_proxy_list: str) {
    mutex_lock(c.lock);
    c.no_proxy = no_proxy_list;
    mutex_unlock(c.lock);
}

pub fn disable_proxy(c: Client) {
    mutex_lock(c.lock);
    c.proxy_mode = PROXY_NONE;
    c.proxy_url = "";
    mutex_unlock(c.lock);
}

pub fn h2_count(c: Client) -> int {
    mutex_lock(c.lock);
    let n = 0;
    for e in c.h2_pool {
        if !http2.client_is_closed(e.h2) {
            n = n + 1;
        }
    }
    mutex_unlock(c.lock);
    return n;
}

fn tr_alive(t: Transport) -> bool {
    if t.ssl == nullptr {
        return net.idle_alive(t.fd);
    }
    return net.tls_idle_alive(t.ssl);
}

// Newest first: the most recently used connection is the one least
// likely to have been closed by the server's own idle timer.
//
// Every connection taken from the pool is PROBED before use. Servers
// close idle connections on timers of their own -- Node's default is 5
// seconds -- and a request written onto a connection the server already
// closed fails in a way that cannot be told apart from the server
// failing mid-request. The probe is one non-blocking MSG_PEEK: no
// latency, nothing consumed.
fn take_idle(c: Client, key: str) -> Lease {
    let found = false;
    let got = Transport { fd: 0, ssl: nullptr };
    let now = time.mono();
    let keep: [Idle] = [];
    mutex_lock(c.lock);
    let i = len(c.idle) - 1;
    while i >= 0 {
        let it = c.idle[i];
        let expired = now - it.since > c.idle_timeout;
        if expired {
            tr_close(it.t);
        } else if !found && it.key == key {
            if tr_alive(it.t) {
                found = true;
                got = it.t;
            } else {
                tr_close(it.t);     // closed or chatty while idle
            }
        } else {
            keep = [it] + keep;
        }
        i = i - 1;
    }
    c.idle = keep;
    if found {
        c.reuses = c.reuses + 1;
    }
    mutex_unlock(c.lock);
    return Lease { found: found, t: got };
}

fn put_idle(c: Client, key: str, t: Transport) {
    mutex_lock(c.lock);
    let same = 0;
    for it in c.idle {
        if it.key == key {
            same = same + 1;
        }
    }
    if same >= c.max_idle_per_host {
        mutex_unlock(c.lock);
        tr_close(t);
        return;
    }
    c.idle = c.idle + [Idle { key: key, t: t, since: time.mono() }];
    if len(c.idle) > MAX_IDLE_TOTAL {
        tr_close(c.idle[0].t);      // oldest overall
        c.idle = c.idle[1..];
    }
    mutex_unlock(c.lock);
}

fn take_h2(c: Client, key: str) -> H2Lease {
    let found = false;
    let got_id = 0;
    let got = no_h2_client();
    let keep: [H2Entry] = [];
    mutex_lock(c.lock);
    for e in c.h2_pool {
        if http2.client_is_closed(e.h2) {
            continue;
        }
        if !found && e.key == key {
            found = true;
            got_id = e.id;
            got = e.h2;
        }
        push(keep, e);
    }
    c.h2_pool = keep;
    if found {
        c.reuses = c.reuses + 1;
    }
    mutex_unlock(c.lock);
    return H2Lease { found: found, id: got_id, h2: got };
}

// Store `h2` under `key`, or return an already-pooled live connection if
// a concurrent dial beat us to it (closing the duplicate outside `c.lock`).
fn put_h2(c: Client, key: str, h2: http2.Client) -> H2Lease {
    let to_close: [http2.Client] = [];
    let win_id = 0;
    let win_h2 = h2;
    mutex_lock(c.lock);
    let keep: [H2Entry] = [];
    let existing_found = false;
    for e in c.h2_pool {
        if http2.client_is_closed(e.h2) {
            continue;
        }
        if e.key == key && !existing_found {
            existing_found = true;
            win_id = e.id;
            win_h2 = e.h2;
        }
        push(keep, e);
    }
    if existing_found {
        c.h2_pool = keep;
        c.reuses = c.reuses + 1;
        push(to_close, h2);
    } else {
        win_id = c.h2_seq;
        c.h2_seq = c.h2_seq + 1;
        push(keep, H2Entry { id: win_id, key: key, h2: h2 });
        if len(keep) > MAX_IDLE_TOTAL {
            push(to_close, keep[0].h2);
            keep = keep[1..];
        }
        c.h2_pool = keep;
    }
    mutex_unlock(c.lock);
    for dead in to_close {
        http2.client_close(dead);
    }
    return H2Lease { found: true, id: win_id, h2: win_h2 };
}

fn evict_h2(c: Client, id: int) {
    mutex_lock(c.lock);
    let keep: [H2Entry] = [];
    for e in c.h2_pool {
        if e.id != id {
            push(keep, e);
        }
    }
    c.h2_pool = keep;
    mutex_unlock(c.lock);
}

fn count_dial(c: Client) {
    mutex_lock(c.lock);
    c.dials = c.dials + 1;
    mutex_unlock(c.lock);
}

// Retrying is sound only when the request may be repeated. A POST that
// died on a stale connection might have reached the server before the
// connection did, and sending it twice could charge a card twice. The
// probe in take_idle is what protects a POST; this is the backstop for
// the narrow race where the server closes between the probe and the
// write.
fn idempotent(method: str) -> bool {
    return method == "GET" || method == "HEAD" || method == "OPTIONS" ||
           method == "TRACE" || method == "PUT" || method == "DELETE";
}

fn conn_close_requested(headers: map[str]str) -> bool {
    if !has(headers, "connection") {
        return false;
    }
    return strings.contains(strings.to_lower(headers["connection"]), "close");
}

fn map_to_h2_headers(headers: map[str]str, drop_proxy_auth: bool)
        -> [http2.Header] {
    let out: [http2.Header] = [];
    for k, v in headers {
        let lk = strings.to_lower(k);
        if lk == "host" || lk == "content-length" || lk == "connection" ||
           lk == "keep-alive" || lk == "proxy-connection" ||
           lk == "transfer-encoding" || lk == "upgrade" {
            continue;
        }
        if drop_proxy_auth && lk == "proxy-authorization" {
            continue;
        }
        if lk == "te" {
            if strings.to_lower(trim_ows(v)) != "trailers" {
                continue;
            }
            push(out, http2.Header { name: "te", value: "trailers" });
            continue;
        }
        push(out, http2.Header { name: lk, value: clean_field(v) });
    }
    return out;
}

gc struct H2ParsedHeaders {
    headers: map[str]str,
    set_cookies: [str],
}

fn parse_h2_headers(hs: [http2.Header]) -> H2ParsedHeaders {
    let out: map[str]str = {};
    let sc: [str] = [];
    for h in hs {
        let name = strings.to_lower(h.name);
        if name == "set-cookie" {
            push(sc, h.value);
        }
        if has(out, name) {
            out[name] = out[name] + ", " + h.value;
        } else {
            out[name] = h.value;
        }
    }
    return H2ParsedHeaders { headers: out, set_cookies: sc };
}

fn h2_response_to_httpc(r: http2.Response) -> result[Response, str] {
    let sr = to_int(r.status);
    guard let code = sr else {
        return err("malformed http2 status: " + r.status);
    }
    let parsed = parse_h2_headers(r.headers);
    return ok(Response {
        status: code, status_text: "", proto: "HTTP/2",
        headers: parsed.headers, body: r.body, url: "",
        set_cookies: parsed.set_cookies
    });
}

fn h2_limits_for_client() -> http2.Limits {
    return http2.default_limits();
}

fn should_retry_h2_err(err_msg: str, reused: bool, method: str,
                       deadline: until) -> bool {
    if until_hit(deadline) {
        return false;
    }
    if err_msg == "http2 call: refused by GOAWAY; retry on a new connection" {
        return true;
    }
    if reused && idempotent(method) && err_msg != "timeout" {
        return true;
    }
    return false;
}

// ---- streaming response ----------------------------------------------

let BODY_NONE = 0;
let BODY_CL = 1;
let BODY_CHUNKED = 2;
let BODY_EOF = 3;
let BODY_H2 = 4;

pub gc struct StreamResponse {
    status: int,
    status_text: str,
    proto: str,
    headers: map[str]str,
    url: str,
    set_cookies: [str],
    mode: int,
    r: Reader,
    remaining: int,
    chunk_rem: int,
    need_chunk_crlf: bool,
    client: Client,
    pool_key: str,
    can_reuse: bool,
    returned: bool,
    eof: bool,
    closed: bool,
    h2_stream: opt[http2.Stream],
    h2_oneshot: opt[http2.Client],
}

fn stream_finish_h1(sr: StreamResponse) {
    sr.eof = true;
    if sr.returned {
        return;
    }
    sr.returned = true;
    let reusable = sr.can_reuse && !sr.r.eof && len(sr.r.buf) == 0;
    if reusable {
        put_idle(sr.client, sr.pool_key, sr.r.t);
    } else {
        tr_close(sr.r.t);
    }
}

fn stream_abort_h1(sr: StreamResponse) {
    sr.closed = true;
    if sr.returned {
        return;
    }
    sr.returned = true;
    tr_close(sr.r.t);
}

pub fn stream_header(sr: StreamResponse, name: str) -> opt[str] {
    let k = strings.to_lower(name);
    if has(sr.headers, k) {
        return some(sr.headers[k]);
    }
    return none;
}

pub fn stream_close(sr: StreamResponse) {
    if sr.mode == BODY_H2 {
        if let st = sr.h2_stream {
            http2.stream_close(st);
        }
        if let h2o = sr.h2_oneshot {
            http2.client_close(h2o);
            sr.h2_oneshot = none;
        }
        sr.closed = true;
        return;
    }
    if !sr.eof && !sr.returned {
        stream_abort_h1(sr);
        return;
    }
    sr.closed = true;
}

pub fn stream_read(sr: StreamResponse, deadline: until) -> result[opt[bytes], str] {
    if sr.closed {
        return err("stream closed");
    }
    if sr.eof {
        return ok(none);
    }
    if sr.mode == BODY_H2 {
        if let st = sr.h2_stream {
            let rr = http2.stream_read(st, deadline);
            guard let opt_chunk = rr else let e = err_of(rr) {
                if !http2.is_timeout(e) {
                    sr.closed = true;
                    if let h2o = sr.h2_oneshot {
                        http2.client_close(h2o);
                        sr.h2_oneshot = none;
                    }
                }
                return err(e);
            }
            guard let chunk = opt_chunk else {
                sr.eof = true;
                if let h2o = sr.h2_oneshot {
                    http2.client_close(h2o);
                    sr.h2_oneshot = none;
                }
                return ok(none);
            }
            return ok(some(chunk));
        }
        sr.eof = true;
        return ok(none);
    }
    if sr.mode == BODY_CL {
        while len(sr.r.buf) == 0 {
            let fr = fill_more(sr.r, deadline);
            guard let more = fr else let e = err_of(fr) {
                if !http2.is_timeout(e) {
                    stream_abort_h1(sr);
                }
                return err(e);
            }
            if !more {
                stream_abort_h1(sr);
                return err("connection closed with " + to_str(sr.remaining) +
                           " body bytes outstanding");
            }
        }
        let n = len(sr.r.buf);
        if n > sr.remaining {
            n = sr.remaining;
        }
        let out = sr.r.buf[0..n];
        sr.r.buf = sr.r.buf[n..];
        sr.remaining = sr.remaining - n;
        if sr.remaining == 0 {
            stream_finish_h1(sr);
        }
        return ok(some(out));
    }
    if sr.mode == BODY_EOF {
        while len(sr.r.buf) == 0 {
            if sr.r.eof {
                stream_finish_h1(sr);
                return ok(none);
            }
            let fr = fill_more(sr.r, deadline);
            guard let more = fr else let e = err_of(fr) {
                if !http2.is_timeout(e) {
                    stream_abort_h1(sr);
                }
                return err(e);
            }
            if !more {
                stream_finish_h1(sr);
                return ok(none);
            }
        }
        let out = sr.r.buf;
        sr.r.buf = b"";
        return ok(some(out));
    }
    // BODY_CHUNKED
    while true {
        if sr.need_chunk_crlf {
            while len(sr.r.buf) < 2 {
                let fr = fill_more(sr.r, deadline);
                guard let more = fr else let e = err_of(fr) {
                    if !http2.is_timeout(e) {
                        stream_abort_h1(sr);
                    }
                    return err(e);
                }
                if !more {
                    stream_abort_h1(sr);
                    return err("connection closed inside a chunk body");
                }
            }
            if sr.r.buf[0] != 13 || sr.r.buf[1] != 10 {
                stream_abort_h1(sr);
                return err("malformed chunk terminator");
            }
            sr.r.buf = sr.r.buf[2..];
            sr.need_chunk_crlf = false;
        }
        if sr.chunk_rem == 0 {
            let eol = find_crlf(sr.r.buf, 0);
            while eol < 0 {
                if len(sr.r.buf) > MAX_CHUNK_LINE {
                    stream_abort_h1(sr);
                    return err("chunk size line too long");
                }
                let fr = fill_more(sr.r, deadline);
                guard let more = fr else let e = err_of(fr) {
                    if !http2.is_timeout(e) {
                        stream_abort_h1(sr);
                    }
                    return err(e);
                }
                if !more {
                    stream_abort_h1(sr);
                    return err("connection closed inside a chunk header");
                }
                eol = find_crlf(sr.r.buf, 0);
            }
            let size = parse_chunk_size(to_str(sr.r.buf[0..eol]));
            if size < 0 {
                stream_abort_h1(sr);
                return err("malformed chunk size");
            }
            sr.r.buf = sr.r.buf[eol + 2..];
            if size == 0 {
                let dt = discard_chunk_trailers(sr.r, deadline);
                guard let _ok = dt else let e = err_of(dt) {
                    if !http2.is_timeout(e) {
                        stream_abort_h1(sr);
                    }
                    return err(e);
                }
                stream_finish_h1(sr);
                return ok(none);
            }
            sr.chunk_rem = size;
        }
        if len(sr.r.buf) == 0 {
            let fr = fill_more(sr.r, deadline);
            guard let more = fr else let e = err_of(fr) {
                if !http2.is_timeout(e) {
                    stream_abort_h1(sr);
                }
                return err(e);
            }
            if !more {
                stream_abort_h1(sr);
                return err("connection closed inside a chunk body");
            }
        }
        let n = len(sr.r.buf);
        if n > sr.chunk_rem {
            n = sr.chunk_rem;
        }
        let out = sr.r.buf[0..n];
        sr.r.buf = sr.r.buf[n..];
        sr.chunk_rem = sr.chunk_rem - n;
        if sr.chunk_rem == 0 {
            if len(sr.r.buf) >= 2 {
                if sr.r.buf[0] != 13 || sr.r.buf[1] != 10 {
                    stream_abort_h1(sr);
                    return err("malformed chunk terminator");
                }
                sr.r.buf = sr.r.buf[2..];
            } else {
                sr.need_chunk_crlf = true;
            }
        }
        return ok(some(out));
    }
    return ok(none);
}

pub fn stream_read_all(sr: StreamResponse, max_bytes: int, deadline: until)
        -> result[bytes, str] {
    if max_bytes < 0 {
        stream_close(sr);
        return err("max_bytes must be non-negative");
    }
    let out = b"";
    while true {
        let rr = stream_read(sr, deadline);
        guard let opt_chunk = rr else let e = err_of(rr) {
            stream_close(sr);
            return err(e);
        }
        guard let chunk = opt_chunk else {
            stream_close(sr);
            return ok(out);
        }
        if len(out) + len(chunk) > max_bytes {
            stream_close(sr);
            return err("response body exceeds limit");
        }
        out = out + chunk;
    }
    return ok(out);
}

// ---- connection acquisition & protocol dispatch ----------------------

fn open_h1_stream_from_head(c: Client, key: str, method: str, r: Reader,
                            resp: Response, pooled: bool)
        -> result[StreamResponse, str] {
    let can_reuse = pooled && r.http11 && !conn_close_requested(resp.headers);
    let mode = BODY_EOF;
    let remaining = 0;

    if method == "HEAD" || resp.status == 204 || resp.status == 304 ||
       (resp.status >= 100 && resp.status < 200) {
        mode = BODY_NONE;
    } else if has(resp.headers, "transfer-encoding") {
        let te = strings.to_lower(resp.headers["transfer-encoding"]);
        if !strings.contains(te, "chunked") {
            tr_close(r.t);
            return err("unsupported Transfer-Encoding: " + te);
        }
        mode = BODY_CHUNKED;
    } else if has(resp.headers, "content-length") {
        let cr = to_int(trim_ows(resp.headers["content-length"]));
        guard let n = cr else let e = err_of(cr) {
            tr_close(r.t);
            return err("bad Content-Length: " + e);
        }
        if n < 0 {
            tr_close(r.t);
            return err("negative Content-Length");
        }
        mode = BODY_CL;
        remaining = n;
    } else {
        mode = BODY_EOF;
        can_reuse = false;
    }

    let sr = StreamResponse {
        status: resp.status, status_text: resp.status_text, proto: resp.proto,
        headers: resp.headers, url: "", set_cookies: resp.set_cookies,
        mode: mode, r: r, remaining: remaining, chunk_rem: 0,
        need_chunk_crlf: false, client: c, pool_key: key,
        can_reuse: can_reuse, returned: false, eof: false, closed: false,
        h2_stream: none, h2_oneshot: none
    };
    if mode == BODY_NONE || (mode == BODY_CL && remaining == 0) {
        stream_finish_h1(sr);
    }
    return ok(sr);
}

fn call_h2_buffered(h2: http2.Client, method: str, u: Url, headers: map[str]str,
                    body: bytes, body_stream: opt[chan[bytes]],
                    content_length: int, deadline: until)
        -> result[http2.Response, str] {
    let auth = host_header(u);
    let path = clean_target(u.path);
    let h2_hs = map_to_h2_headers(headers, true);
    if let _bs = body_stream {
        let or = http2.client_open_stream(h2, method, u.scheme, auth, path,
                                          h2_hs, body, body_stream,
                                          content_length, deadline);
        guard let st = or else let e = err_of(or) {
            return err(e);
        }
        let out = b"";
        while true {
            let rr = http2.stream_read(st, deadline);
            guard let opt_chunk = rr else let e = err_of(rr) {
                http2.stream_close(st);
                return err(e);
            }
            guard let chunk = opt_chunk else {
                break;
            }
            if len(out) + len(chunk) > MAX_BODY {
                http2.stream_close(st);
                return err("response body exceeds the 32 MiB limit");
            }
            out = out + chunk;
        }
        let trailers = http2.stream_trailers(st);
        http2.stream_close(st);
        return ok(http2.Response {
            status: st.status, headers: st.headers, body: out, trailers: trailers
        });
    }
    return http2.client_call_until(h2, method, u.scheme, auth, path, h2_hs,
                                   body, deadline, MAX_BODY);
}

fn exchange(c: Client, method: str, u: Url, headers: map[str]str,
            body: bytes, body_stream: opt[chan[bytes]], content_length: int,
            ca_path: str, deadline: until) -> result[Response, str] {
    let prx = resolve_proxy(c, u);
    guard let proxy = prx else let e = err_of(prx) {
        return err(e);
    }
    // The key includes the CA bundle and proxy configuration: a connection
    // verified against one trust anchor or dialed through one proxy must
    // never be handed to a request that asked for another.
    let key = origin_of(u) + "|" + ca_path + "|" + proxy.key;
    let pooled = c.max_idle_per_host > 0;
    let h2_enabled = c.enable_http2 && u.scheme == "https";
    let force_fresh = false;
    let has_req_stream = false;
    if let _bs = body_stream {
        has_req_stream = true;
    }

    while true {
        if h2_enabled && pooled && !force_fresh {
            let h2l = take_h2(c, key);
            if h2l.found {
                let res = call_h2_buffered(h2l.h2, method, u, headers, body,
                                           body_stream, content_length, deadline);
                if let h2r = res {
                    return h2_response_to_httpc(h2r);
                }
                let e = err_of(res);
                evict_h2(c, h2l.id);
                if !has_req_stream && should_retry_h2_err(e, true, method, deadline) {
                    force_fresh = true;
                    continue;
                }
                return err(e);
            }
        }

        let reused = false;
        let t = Transport { fd: 0, ssl: nullptr };
        if pooled && !force_fresh {
            let lease = take_idle(c, key);
            if lease.found {
                reused = true;
                t = lease.t;
            }
        }
        let negotiated_h2 = false;
        if !reused {
            let offer_h2 = h2_enabled;
            let cr = connect_with_proxy(u, proxy, ca_path, offer_h2, deadline);
            guard let dialed = cr else let e = err_of(cr) {
                return err(e);
            }
            t = dialed.t;
            negotiated_h2 = dialed.is_h2;
            count_dial(c);
        }

        if negotiated_h2 {
            let sr = http2.client_start(http2.transport_tls(t.ssl),
                                        h2_limits_for_client());
            guard let fresh_h2 = sr else let e = err_of(sr) {
                tr_close(t);
                return err(e);
            }
            let active_h2 = fresh_h2;
            let active_id = 0;
            if pooled {
                let leased = put_h2(c, key, fresh_h2);
                active_h2 = leased.h2;
                active_id = leased.id;
            }
            let res = call_h2_buffered(active_h2, method, u, headers, body,
                                       body_stream, content_length, deadline);
            if !pooled {
                http2.client_close(active_h2);
            }
            if let h2r = res {
                return h2_response_to_httpc(h2r);
            }
            let e = err_of(res);
            if pooled {
                evict_h2(c, active_id);
            }
            return err(e);
        }

        let can_retry = reused && idempotent(method) && !has_req_stream;

        let sr = send_h1_request(t, method, u, headers, body, body_stream,
                                 content_length, pooled, proxy, deadline);
        guard let _ok = sr else let e = err_of(sr) {
            tr_close(t);
            if can_retry && !until_hit(deadline) {
                force_fresh = true;
                continue;
            }
            return err("send: " + e);
        }

        let r = Reader { t: t, buf: b"", eof: false, got_any: false,
                         http11: false };
        let rr = read_response(r, method, deadline);
        guard let resp = rr else let e = err_of(rr) {
            tr_close(t);
            if can_retry && !r.got_any && !until_hit(deadline) {
                force_fresh = true;
                continue;
            }
            return err(e);
        }

        let reusable = pooled && r.http11 && !r.eof && len(r.buf) == 0 &&
                       !conn_close_requested(resp.headers);
        if reusable {
            put_idle(c, key, t);
        } else {
            tr_close(t);
        }
        return ok(resp);
    }
    return err("unreachable");
}

fn h2_stream_to_httpc(c: Client, key: str, st: http2.Stream,
                       oneshot_h2: opt[http2.Client]) -> StreamResponse {
    let sc_int = 0;
    if let n = to_int(st.status) {
        sc_int = n;
    }
    let parsed = parse_h2_headers(st.headers);
    let empty_r = Reader { t: Transport { fd: 0, ssl: nullptr },
                           buf: b"", eof: true, got_any: true,
                           http11: false };
    return StreamResponse {
        status: sc_int, status_text: "", proto: "HTTP/2",
        headers: parsed.headers, url: "",
        set_cookies: parsed.set_cookies, mode: BODY_H2,
        r: empty_r, remaining: 0, chunk_rem: 0,
        need_chunk_crlf: false, client: c, pool_key: key,
        can_reuse: false, returned: true, eof: false,
        closed: false, h2_stream: some(st), h2_oneshot: oneshot_h2
    };
}

fn open_exchange(c: Client, method: str, u: Url, headers: map[str]str,
                 body: bytes, body_stream: opt[chan[bytes]],
                 content_length: int, ca_path: str, deadline: until)
        -> result[StreamResponse, str] {
    let prx = resolve_proxy(c, u);
    guard let proxy = prx else let e = err_of(prx) {
        return err(e);
    }
    let key = origin_of(u) + "|" + ca_path + "|" + proxy.key;
    let pooled = c.max_idle_per_host > 0;
    let h2_enabled = c.enable_http2 && u.scheme == "https";
    let force_fresh = false;
    let auth = host_header(u);
    let has_req_stream = false;
    if let _bs = body_stream {
        has_req_stream = true;
    }

    while true {
        if h2_enabled && pooled && !force_fresh {
            let h2l = take_h2(c, key);
            if h2l.found {
                let h2_hs = map_to_h2_headers(headers, true);
                let sr = http2.client_open_stream(h2l.h2, method, u.scheme, auth,
                                                  clean_target(u.path), h2_hs,
                                                  body, body_stream,
                                                  content_length, deadline);
                if let st = sr {
                    return ok(h2_stream_to_httpc(c, key, st, none));
                }
                let e = err_of(sr);
                evict_h2(c, h2l.id);
                if !has_req_stream && should_retry_h2_err(e, true, method, deadline) {
                    force_fresh = true;
                    continue;
                }
                return err(e);
            }
        }

        let reused = false;
        let t = Transport { fd: 0, ssl: nullptr };
        if pooled && !force_fresh {
            let lease = take_idle(c, key);
            if lease.found {
                reused = true;
                t = lease.t;
            }
        }
        let negotiated_h2 = false;
        if !reused {
            let offer_h2 = h2_enabled;
            let cr = connect_with_proxy(u, proxy, ca_path, offer_h2, deadline);
            guard let dialed = cr else let e = err_of(cr) {
                return err(e);
            }
            t = dialed.t;
            negotiated_h2 = dialed.is_h2;
            count_dial(c);
        }

        if negotiated_h2 {
            let sr = http2.client_start(http2.transport_tls(t.ssl),
                                        h2_limits_for_client());
            guard let fresh_h2 = sr else let e = err_of(sr) {
                tr_close(t);
                return err(e);
            }
            let active_h2 = fresh_h2;
            let active_id = 0;
            let oneshot_h2: opt[http2.Client] = some(active_h2);
            if pooled {
                let leased = put_h2(c, key, fresh_h2);
                active_h2 = leased.h2;
                active_id = leased.id;
                oneshot_h2 = none;
            }
            let h2_hs = map_to_h2_headers(headers, true);
            let or = http2.client_open_stream(active_h2, method, u.scheme, auth,
                                              clean_target(u.path), h2_hs,
                                              body, body_stream,
                                              content_length, deadline);
            guard let st = or else let e = err_of(or) {
                if pooled {
                    evict_h2(c, active_id);
                } else {
                    http2.client_close(active_h2);
                }
                return err(e);
            }
            return ok(h2_stream_to_httpc(c, key, st, oneshot_h2));
        }

        let can_retry = reused && idempotent(method) && !has_req_stream;

        let sr = send_h1_request(t, method, u, headers, body, body_stream,
                                 content_length, pooled, proxy, deadline);
        guard let _ok = sr else let e = err_of(sr) {
            tr_close(t);
            if can_retry && !until_hit(deadline) {
                force_fresh = true;
                continue;
            }
            return err("send: " + e);
        }

        let r = Reader { t: t, buf: b"", eof: false, got_any: false,
                         http11: false };
        let hr = read_response_head(r, deadline);
        guard let head_resp = hr else let e = err_of(hr) {
            tr_close(t);
            if can_retry && !r.got_any && !until_hit(deadline) {
                force_fresh = true;
                continue;
            }
            return err(e);
        }
        return open_h1_stream_from_head(c, key, method, r, head_resp, pooled);
    }
    return err("unreachable");
}

// ---- cookies (RFC 6265) --------------------------------------------------
//
// OFF BY DEFAULT, which is the opposite of a browser and deliberately so.
// A browser jar belongs to one person. A server's Client is usually
// shared -- one per process, used on behalf of every user it serves --
// and a jar on that client would store user A's session cookie and send
// it on user B's request. Go's http.Client makes the same call (Jar is
// nil unless set). A program that is itself acting as one client -- a
// scraper, a test driver, an integration against a login-based API --
// turns it on per Client with enable_cookies, and scopes the Client to
// that one identity.
//
// No public-suffix list is applied: nothing in slang ships one, and an
// embedded copy goes stale. The consequence is stated rather than
// hidden: a response from a.example.co.uk may set a cookie for Domain
// co.uk, and this jar will then send it to every *.co.uk host. A bare
// single-label Domain ("com") is still refused, which stops the common
// case but not that one.

pub gc struct Cookie {
    name: str,
    value: str,
    domain: str,      // lowercase, no leading dot
    path: str,
    host_only: bool,  // set without a Domain attribute: exact host only
    secure: bool,
    expires: int,     // unix nanoseconds; 0 for a session cookie
    seq: int,         // creation order, which RFC 6265 sorts on
}

// Bounds on what servers can make the jar hold. The per-cookie and
// per-domain figures are RFC 6265 section 6.1's minimums for a user
// agent; a client that honours no limit can be grown without bound by
// any server it talks to.
let MAX_COOKIE_BYTES = 4096;
let MAX_COOKIES_PER_DOMAIN = 50;
let MAX_COOKIES_TOTAL = 3000;

pub fn enable_cookies(c: Client) {
    mutex_lock(c.lock);
    c.cookies_on = true;
    mutex_unlock(c.lock);
}

pub fn clear_cookies(c: Client) {
    mutex_lock(c.lock);
    let none_left: [Cookie] = [];
    c.jar = none_left;
    mutex_unlock(c.lock);
}

fn is_ip_host(h: str) -> bool {
    if strings.contains(h, ":") {
        return true;
    }
    let b = to_bytes(h);
    if len(b) == 0 {
        return false;
    }
    let i = 0;
    while i < len(b) {
        if !((b[i] >= 48 && b[i] <= 57) || b[i] == 46) {
            return false;
        }
        i = i + 1;
    }
    return true;
}

// RFC 6265 5.1.3. An IP address only ever matches itself: "1.2.3.4" is
// not a subdomain of "2.3.4".
fn domain_match(host: str, domain: str) -> bool {
    if host == domain {
        return true;
    }
    if is_ip_host(host) {
        return false;
    }
    return strings.has_suffix(host, "." + domain);
}

fn request_path(p: str) -> str {
    let q = strings.find(p, "?");
    if q >= 0 {
        p = strings.slice(p, 0, q);
    }
    let f = strings.find(p, "#");
    if f >= 0 {
        p = strings.slice(p, 0, f);
    }
    if p == "" {
        return "/";
    }
    return p;
}

// RFC 6265 5.1.4: the directory of the request path.
fn default_path(p: str) -> str {
    let rp = request_path(p);
    if !strings.has_prefix(rp, "/") {
        return "/";
    }
    let last = strings.rfind(rp, "/");
    if last <= 0 {
        return "/";
    }
    return strings.slice(rp, 0, last);
}

// RFC 6265 5.1.4. "/api" matches "/api" and "/api/x" but NOT "/apix":
// a bare prefix test would send a cookie scoped to one path to its
// unrelated neighbours.
fn path_match(req: str, cp: str) -> bool {
    if req == cp {
        return true;
    }
    if strings.has_prefix(req, cp) {
        if strings.has_suffix(cp, "/") {
            return true;
        }
        if strings.slice(req, len(cp), len(cp) + 1) == "/" {
            return true;
        }
    }
    return false;
}

// ---- cookie dates (RFC 6265 5.1.1) ----------------------------------------
//
// Not HTTP-date. Real servers send every historical format -- RFC 1123,
// RFC 850 with two-digit years, asctime, and assorted inventions -- so
// the RFC defines a deliberately lenient token-scanning algorithm rather
// than a grammar, and this is that algorithm.

fn is_date_delim(b: int) -> bool {
    return b == 9 || (b >= 32 && b <= 47) || (b >= 59 && b <= 64) ||
           (b >= 91 && b <= 96) || (b >= 123 && b <= 126);
}

gc struct DateParts {
    ok: bool,
    a: int,
    b: int,
    c: int,
}

fn no_parts() -> DateParts {
    return DateParts { ok: false, a: 0, b: 0, c: 0 };
}

// Leading digits of t, between lo and hi of them, followed by the end or
// a non-digit. Returns the value, or -1.
fn lead_digits(t: bytes, lo: int, hi: int) -> int {
    let n = 0;
    let v = 0;
    while n < len(t) && t[n] >= 48 && t[n] <= 57 {
        v = v * 10 + (t[n] - 48);
        n = n + 1;
        if n > hi {
            return -1;
        }
    }
    if n < lo {
        return -1;
    }
    return v;
}

// hms-time = 1*2DIGIT ":" 1*2DIGIT ":" 1*2DIGIT, then anything non-digit.
fn parse_hms(t: bytes) -> DateParts {
    let vals = [0, 0, 0];
    let i = 0;
    let k = 0;
    while k < 3 {
        let n = 0;
        let v = 0;
        while i < len(t) && t[i] >= 48 && t[i] <= 57 && n < 3 {
            v = v * 10 + (t[i] - 48);
            i = i + 1;
            n = n + 1;
        }
        if n < 1 || n > 2 {
            return no_parts();
        }
        vals[k] = v;
        if k < 2 {
            if i >= len(t) || t[i] != 58 {
                return no_parts();
            }
            i = i + 1;
        }
        k = k + 1;
    }
    if i < len(t) && t[i] >= 48 && t[i] <= 57 {
        return no_parts();
    }
    return DateParts { ok: true, a: vals[0], b: vals[1], c: vals[2] };
}

fn month_of(t: str) -> int {
    if len(t) < 3 {
        return 0;
    }
    let m = strings.to_lower(strings.slice(t, 0, 3));
    let names = ["jan", "feb", "mar", "apr", "may", "jun",
                 "jul", "aug", "sep", "oct", "nov", "dec"];
    let i = 0;
    while i < 12 {
        if names[i] == m {
            return i + 1;
        }
        i = i + 1;
    }
    return 0;
}

fn is_leap(y: int) -> bool {
    return (y % 4 == 0 && y % 100 != 0) || y % 400 == 0;
}

fn days_in_month(y: int, m: int) -> int {
    if m == 2 {
        if is_leap(y) {
            return 29;
        }
        return 28;
    }
    if m == 4 || m == 6 || m == 9 || m == 11 {
        return 30;
    }
    return 31;
}

// Days since 1970-01-01 for a proleptic Gregorian date (Hinnant's
// days_from_civil). Only called with year >= 1601, so every division
// here is of a non-negative number and truncation is floor.
fn days_from_civil(y: int, m: int, d: int) -> int {
    let yy = y;
    if m <= 2 {
        yy = y - 1;
    }
    let era = yy / 400;
    let yoe = yy - era * 400;
    let mp = (m + 9) % 12;
    let doy = (153 * mp + 2) / 5 + d - 1;
    let doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + doe - 719468;
}

// Unix nanoseconds, or -1 when the string is not a cookie date.
pub fn parse_cookie_date(s: str) -> int {
    let b = to_bytes(s);
    let tokens: [bytes] = [];
    let i = 0;
    while i < len(b) {
        while i < len(b) && is_date_delim(b[i]) {
            i = i + 1;
        }
        let start = i;
        while i < len(b) && !is_date_delim(b[i]) {
            i = i + 1;
        }
        if i > start {
            push(tokens, b[start..i]);
        }
    }

    let have_time = false;
    let have_day = false;
    let have_month = false;
    let have_year = false;
    let hh = 0;
    let mi = 0;
    let ss = 0;
    let day = 0;
    let month = 0;
    let year = 0;
    for t in tokens {
        if !have_time {
            let hp = parse_hms(t);
            if hp.ok {
                have_time = true;
                hh = hp.a;
                mi = hp.b;
                ss = hp.c;
                continue;
            }
        }
        if !have_day {
            let d = lead_digits(t, 1, 2);
            if d >= 0 {
                have_day = true;
                day = d;
                continue;
            }
        }
        if !have_month {
            let m = month_of(to_str(t));
            if m > 0 {
                have_month = true;
                month = m;
                continue;
            }
        }
        if !have_year {
            let y = lead_digits(t, 2, 4);
            if y >= 0 {
                have_year = true;
                year = y;
                continue;
            }
        }
    }
    if !have_time || !have_day || !have_month || !have_year {
        return -1;
    }
    // Two-digit years: 70-99 are 19xx and 00-69 are 20xx (5.1.1 step 3-4).
    if year >= 70 && year <= 99 {
        year = year + 1900;
    } else if year >= 0 && year <= 69 {
        year = year + 2000;
    }
    if year < 1601 || hh > 23 || mi > 59 || ss > 59 {
        return -1;
    }
    if day < 1 || day > days_in_month(year, month) {
        return -1;
    }
    let secs = days_from_civil(year, month, day) * 86400 + hh * 3600 +
               mi * 60 + ss;
    // int64 nanoseconds run out in 2262. A later expiry is clamped to
    // that rather than overflowing into the past, which would delete the
    // cookie it was meant to keep.
    if secs > 9000000000 {
        secs = 9000000000;
    }
    if secs < 0 {
        return -1;
    }
    return secs * 1000000000;
}

// ---- Set-Cookie (RFC 6265 5.2 and 5.3, with 6265bis's Secure rules) ------

fn no_cookie() -> Cookie {
    return Cookie { name: "", value: "", domain: "", path: "",
                    host_only: true, secure: false, expires: 0, seq: 0 };
}

// A Cookie with an empty name means "ignore this line". A cookie whose
// expiry is already past is returned, not dropped: storing it is how a
// server deletes the one it set earlier.
fn parse_set_cookie(raw: str, u: Url, now: int) -> Cookie {
    let parts = strings.split(raw, ";");
    let nv = parts[0];
    let eq = strings.find(nv, "=");
    if eq < 0 {
        return no_cookie();
    }
    let name = strings.trim(strings.slice(nv, 0, eq));
    let value = strings.trim(strings.slice(nv, eq + 1, len(nv)));
    if name == "" || len(name) + len(value) > MAX_COOKIE_BYTES {
        return no_cookie();
    }

    let host = strings.to_lower(u.host);
    let domain_attr = "";
    let path = default_path(u.path);
    let secure = false;
    let from_expires = 0;
    let have_expires = false;
    let from_max_age = 0;
    let have_max_age = false;

    let i = 1;
    while i < len(parts) {
        let a = parts[i];
        i = i + 1;
        let ae = strings.find(a, "=");
        let key = "";
        let val = "";
        if ae < 0 {
            key = strings.to_lower(strings.trim(a));
        } else {
            key = strings.to_lower(strings.trim(strings.slice(a, 0, ae)));
            val = strings.trim(strings.slice(a, ae + 1, len(a)));
        }
        if key == "expires" {
            let d = parse_cookie_date(val);
            if d >= 0 {
                have_expires = true;
                from_expires = d;
                if from_expires == 0 {
                    from_expires = 1;     // 0 means "session cookie"
                }
            }
        } else if key == "max-age" {
            let mr = to_int(val);
            guard let delta = mr else {
                continue;               // not an integer: ignore the attribute
            }
            have_max_age = true;
            if delta <= 0 {
                from_max_age = 1;       // earliest representable: delete
            } else if delta > 9000000000 {
                from_max_age = now + 9000000000 * 1000000000;
            } else {
                from_max_age = now + delta * 1000000000;
            }
        } else if key == "domain" {
            if val != "" {
                let d = strings.to_lower(val);
                if strings.has_prefix(d, ".") {
                    d = strings.slice(d, 1, len(d));
                }
                domain_attr = d;
            }
        } else if key == "path" {
            if strings.has_prefix(val, "/") {
                path = val;
            } else {
                path = default_path(u.path);
            }
        } else if key == "secure" {
            secure = true;
        }
    }

    let expires = 0;
    if have_max_age {
        expires = from_max_age;         // Max-Age wins over Expires
    } else if have_expires {
        expires = from_expires;
    }

    let domain = host;
    let host_only = true;
    if domain_attr != "" {
        // A bare single label is a TLD, never a cookie scope -- unless it
        // is the host itself ("localhost").
        if domain_attr != host && !strings.contains(domain_attr, ".") {
            return no_cookie();
        }
        if !domain_match(host, domain_attr) {
            return no_cookie();         // a server may not set cookies
        }                               // for somebody else's domain
        domain = domain_attr;
        host_only = false;
    }

    // RFC 6265bis: a cleartext response may not set a Secure cookie. It
    // would otherwise let a network attacker on http:// overwrite the
    // session an https:// login established.
    let https = u.scheme == "https";
    if secure && !https {
        return no_cookie();
    }
    if strings.has_prefix(name, "__Secure-") && !(secure && https) {
        return no_cookie();
    }
    if strings.has_prefix(name, "__Host-") &&
       !(secure && https && domain_attr == "" && path == "/") {
        return no_cookie();
    }

    return Cookie { name: name, value: value, domain: domain, path: path,
                    host_only: host_only, secure: secure, expires: expires,
                    seq: 0 };
}

fn expired(ck: Cookie, now: int) -> bool {
    return ck.expires != 0 && ck.expires <= now;
}

fn store_cookies(c: Client, u: Url, raws: [str]) {
    if len(raws) == 0 {
        return;
    }
    let now = time.wall();
    mutex_lock(c.lock);
    if !c.cookies_on {
        mutex_unlock(c.lock);
        return;
    }
    for raw in raws {
        let ck = parse_set_cookie(raw, u, now);
        if ck.name == "" {
            continue;
        }
        // Same name, domain and path replaces -- and keeps the ORIGINAL
        // creation order, which RFC 6265 5.3 step 11 requires so that an
        // update does not reorder the Cookie header.
        let keep: [Cookie] = [];
        let old_seq = -1;
        for ex in c.jar {
            if ex.name == ck.name && ex.domain == ck.domain &&
               ex.path == ck.path {
                old_seq = ex.seq;
            } else if !expired(ex, now) {
                keep = keep + [ex];
            }
        }
        c.jar = keep;
        if expired(ck, now) {
            continue;                   // that was a deletion
        }
        if old_seq >= 0 {
            ck.seq = old_seq;
        } else {
            ck.seq = c.cookie_seq;
            c.cookie_seq = c.cookie_seq + 1;
        }
        c.jar = c.jar + [ck];

        // Limits evict the OLDEST, so a server flooding the jar pushes
        // out its own earlier cookies before anyone else's.
        let in_domain = 0;
        for ex in c.jar {
            if ex.domain == ck.domain {
                in_domain = in_domain + 1;
            }
        }
        while in_domain > MAX_COOKIES_PER_DOMAIN {
            c.jar = evict_oldest(c.jar, ck.domain);
            in_domain = in_domain - 1;
        }
        while len(c.jar) > MAX_COOKIES_TOTAL {
            c.jar = evict_oldest(c.jar, "");
        }
    }
    mutex_unlock(c.lock);
}

// Record a Set-Cookie line as if `url` had sent it, under exactly the
// rules a real response gets -- the same function does both. For a
// program restoring a session it saved, or seeding a jar for a test.
// Has no effect unless enable_cookies was called, the same as a
// response would not.
pub fn set_cookie(c: Client, url: str, line: str) {
    let ur = parse_url(url);
    guard let u = ur else {
        return;
    }
    store_cookies(c, u, [line]);
}

// Oldest in `domain`, or oldest overall when domain is "".
fn evict_oldest(jar: [Cookie], domain: str) -> [Cookie] {
    let victim = -1;
    let i = 0;
    while i < len(jar) {
        if domain == "" || jar[i].domain == domain {
            if victim < 0 || jar[i].seq < jar[victim].seq {
                victim = i;
            }
        }
        i = i + 1;
    }
    if victim < 0 {
        return jar;
    }
    return jar[0..victim] + jar[victim + 1..];
}

// RFC 6265 5.4: the cookies for this request, longest path first and,
// among equal paths, oldest first.
fn matching_cookies(c: Client, u: Url) -> [Cookie] {
    let now = time.wall();
    let host = strings.to_lower(u.host);
    let rp = request_path(u.path);
    let https = u.scheme == "https";
    let hits: [Cookie] = [];
    mutex_lock(c.lock);
    let keep: [Cookie] = [];
    for ck in c.jar {
        if expired(ck, now) {
            continue;
        }
        keep = keep + [ck];
        let host_ok = false;
        if ck.host_only {
            host_ok = host == ck.domain;
        } else {
            host_ok = domain_match(host, ck.domain);
        }
        if host_ok && path_match(rp, ck.path) && (!ck.secure || https) {
            hits = hits + [ck];
        }
    }
    c.jar = keep;
    mutex_unlock(c.lock);

    let out: [Cookie] = [];
    while len(hits) > 0 {
        let best = 0;
        let j = 1;
        while j < len(hits) {
            let a = hits[j];
            let b = hits[best];
            if len(a.path) > len(b.path) ||
               (len(a.path) == len(b.path) && a.seq < b.seq) {
                best = j;
            }
            j = j + 1;
        }
        out = out + [hits[best]];
        hits = hits[0..best] + hits[best + 1..];
    }
    return out;
}

// What the jar would send to `url` right now. For inspection and tests;
// a request does this itself.
pub fn cookies(c: Client, url: str) -> [Cookie] {
    let ur = parse_url(url);
    guard let u = ur else {
        let none_: [Cookie] = [];
        return none_;
    }
    return matching_cookies(c, u);
}

fn cookie_header(c: Client, u: Url) -> str {
    if !c.cookies_on {
        return "";
    }
    let out = "";
    for ck in matching_cookies(c, u) {
        if out != "" {
            out = out + "; ";
        }
        out = out + ck.name + "=" + ck.value;
    }
    return out;
}

// ---- the request ------------------------------------------------------

pub fn new_request(method: str, url: str) -> Request {
    let h: map[str]str = {};
    return Request { method: method, url: url, headers: h, body: b"",
                     max_redirects: 5, ca_path: "", body_stream: none,
                     content_length: -1 };
}

pub fn set_body_stream(req: Request, ch: chan[bytes], content_length: int) {
    req.body_stream = some(ch);
    req.content_length = content_length;
}

fn clone_headers(src: map[str]str) -> map[str]str {
    let dst: map[str]str = {};
    for k, v in src {
        dst[k] = v;
    }
    return dst;
}

fn hop_headers(c: Client, u: Url, headers: map[str]str) -> map[str]str {
    let hop = headers;
    let jar_cookies = cookie_header(c, u);
    if jar_cookies != "" {
        let merged: map[str]str = {};
        let placed = false;
        for k, v in headers {
            if strings.to_lower(k) == "cookie" {
                merged[k] = v + "; " + jar_cookies;
                placed = true;
            } else {
                merged[k] = v;
            }
        }
        if !placed {
            merged["Cookie"] = jar_cookies;
        }
        hop = merged;
    }
    return hop;
}

fn strip_cross_origin_headers(headers: map[str]str) -> map[str]str {
    let clean: map[str]str = {};
    for k, v in headers {
        let lk = strings.to_lower(k);
        if lk != "authorization" && lk != "cookie" &&
           lk != "proxy-authorization" {
            clean[k] = v;
        }
    }
    return clean;
}

fn run(c: Client, req: Request, deadline: until) -> result[Response, str] {
    let url = req.url;
    let method = req.method;
    let body = req.body;
    let body_stream = req.body_stream;
    let content_length = req.content_length;
    let left = req.max_redirects;
    let ca_path = req.ca_path;

    // A private copy: adding Accept-Encoding, or stripping credentials on
    // a redirect, must not reach back into the caller's Request.
    let headers = clone_headers(req.headers);
    let we_decode = !caller_set(headers, "accept-encoding");
    if we_decode {
        headers["Accept-Encoding"] = "zstd, br, gzip, deflate";
    }

    while true {
        let ur = parse_url(url);
        guard let u = ur else let e = err_of(ur) {
            return err(e);
        }
        let hop = hop_headers(c, u, headers);

        let rr = exchange(c, method, u, hop, body, body_stream, content_length,
                          ca_path, deadline);
        guard let resp = rr else let e = err_of(rr) {
            return err(e);
        }
        resp.url = url;
        store_cookies(c, u, resp.set_cookies);

        if !is_redirect(resp.status) || left <= 0 ||
           !has(resp.headers, "location") {
            if we_decode {
                let dr = decode_body(resp);
                guard let _d = dr else let e = err_of(dr) {
                    return err(e);
                }
            }
            return ok(resp);
        }

        let lr = resolve_location(u, resp.headers["location"]);
        guard let next = lr else let e = err_of(lr) {
            return err(e);
        }
        let nr = parse_url(next);
        guard let nu = nr else let e = err_of(nr) {
            return err("redirect: " + e);
        }
        if origin_of(nu) != origin_of(u) {
            headers = strip_cross_origin_headers(headers);
        }

        let nm = method_after(resp.status, method);
        if nm != method {
            body = b"";
            body_stream = none;
            content_length = -1;
        } else if let _bs = body_stream {
            return err("cannot replay streaming request body on redirect");
        }
        method = nm;
        url = next;
        left = left - 1;
    }
    return err("unreachable");
}

fn drain_redirect_stream(sr: StreamResponse, deadline: until) {
    if sr.mode != BODY_H2 && sr.mode != BODY_EOF {
        let skipped = 0;
        while skipped <= 65536 {
            let rr = stream_read(sr, deadline);
            guard let opt_chunk = rr else { break; }
            guard let chunk = opt_chunk else { break; }
            skipped = skipped + len(chunk);
        }
    }
    stream_close(sr);
}

fn run_open(c: Client, req: Request, deadline: until)
        -> result[StreamResponse, str] {
    let url = req.url;
    let method = req.method;
    let body = req.body;
    let body_stream = req.body_stream;
    let content_length = req.content_length;
    let left = req.max_redirects;
    let ca_path = req.ca_path;
    let headers = clone_headers(req.headers);

    while true {
        let ur = parse_url(url);
        guard let u = ur else let e = err_of(ur) {
            return err(e);
        }
        let hop = hop_headers(c, u, headers);

        let or = open_exchange(c, method, u, hop, body, body_stream,
                               content_length, ca_path, deadline);
        guard let sr = or else let e = err_of(or) {
            return err(e);
        }
        sr.url = url;
        store_cookies(c, u, sr.set_cookies);

        if !is_redirect(sr.status) || left <= 0 ||
           !has(sr.headers, "location") {
            return ok(sr);
        }

        let loc = sr.headers["location"];
        let status = sr.status;
        drain_redirect_stream(sr, deadline);

        let lr = resolve_location(u, loc);
        guard let next = lr else let e = err_of(lr) {
            return err(e);
        }
        let nr = parse_url(next);
        guard let nu = nr else let e = err_of(nr) {
            return err("redirect: " + e);
        }
        if origin_of(nu) != origin_of(u) {
            headers = strip_cross_origin_headers(headers);
        }

        let nm = method_after(status, method);
        if nm != method {
            body = b"";
            body_stream = none;
            content_length = -1;
        } else if let _bs = body_stream {
            return err("cannot replay streaming request body on redirect");
        }
        method = nm;
        url = next;
        left = left - 1;
    }
    return err("unreachable");
}

// Client operations are handle-first package functions -- the idiom
// every stdlib package already uses (sql.exec(db, ...), net.tls_send(ssl,
// ...)). The same operations are also methods on Client -- c.get(url,
// dl) -- defined at the end of this file; the function forms came first,
// when a method could not share a name with a package function.

pub fn client_send(c: Client, req: Request, deadline: until)
        -> result[Response, str] {
    return run(c, req, deadline);
}

pub fn client_get(c: Client, url: str, deadline: until)
        -> result[Response, str] {
    return run(c, new_request("GET", url), deadline);
}

pub fn client_head(c: Client, url: str, deadline: until)
        -> result[Response, str] {
    return run(c, new_request("HEAD", url), deadline);
}

pub fn client_open(c: Client, req: Request, deadline: until)
        -> result[StreamResponse, str] {
    return run_open(c, req, deadline);
}

pub fn client_post(c: Client, url: str, content_type: str, body: bytes,
                   deadline: until) -> result[Response, str] {
    let r = new_request("POST", url);
    r.headers["Content-Type"] = content_type;
    r.body = body;
    return run(c, r, deadline);
}

// How many connections are idle in the pool right now. With dials and
// reuses, the third number that makes the pool's behaviour checkable
// rather than asserted -- and the only one that shows a reuse DECISION
// before the server's own close can mask it.
pub fn idle_count(c: Client) -> int {
    mutex_lock(c.lock);
    let n = len(c.idle);
    mutex_unlock(c.lock);
    return n;
}

// Close every idle connection now. A long-lived service does not need
// this -- idle_timeout reaps them -- but a program about to exit, or a
// test counting connections, does.
pub fn close_idle(c: Client) {
    mutex_lock(c.lock);
    let h1 = c.idle;
    let h2s = c.h2_pool;
    let none_idle: [Idle] = [];
    let none_h2: [H2Entry] = [];
    c.idle = none_idle;
    c.h2_pool = none_h2;
    mutex_unlock(c.lock);
    for it in h1 {
        tr_close(it.t);
    }
    for e in h2s {
        http2.client_close(e.h2);
    }
}

// ---- one-shot -----------------------------------------------------------

// A client that keeps nothing: every request dials, sends
// Connection: close, and closes. Correct for a program making a handful
// of calls; a service making many to the same origin wants new_client.
fn oneshot() -> Client {
    let c = new_client();
    c.max_idle_per_host = 0;
    return c;
}

pub fn open(req: Request, deadline: until) -> result[StreamResponse, str] {
    return run_open(oneshot(), req, deadline);
}

pub fn send(req: Request, deadline: until) -> result[Response, str] {
    return run(oneshot(), req, deadline);
}

pub fn get(url: str, deadline: until) -> result[Response, str] {
    return run(oneshot(), new_request("GET", url), deadline);
}

pub fn head(url: str, deadline: until) -> result[Response, str] {
    return run(oneshot(), new_request("HEAD", url), deadline);
}

pub fn post(url: str, content_type: str, body: bytes,
            deadline: until) -> result[Response, str] {
    let r = new_request("POST", url);
    r.headers["Content-Type"] = content_type;
    r.body = body;
    return run(oneshot(), r, deadline);
}

// ---- methods --------------------------------------------------------------
//
// Client and Response operations as methods, beside the function forms
// above: `c.get(url, dl)` is `httpc.client_get(c, url, dl)`. They share
// names with the one-shot httpc.get / post / head / send, which is why
// they are thin wrappers over the client_ functions rather than calls to
// the same-named ones.

impl Request {
    pub fn set_body_stream(self: Request, ch: chan[bytes], content_length: int) {
        set_body_stream(self, ch, content_length);
    }
}

impl Client {
    pub fn send(self: Client, req: Request, deadline: until)
                -> result[Response, str] {
        return run(self, req, deadline);
    }

    pub fn open(self: Client, req: Request, deadline: until)
                -> result[StreamResponse, str] {
        return client_open(self, req, deadline);
    }

    pub fn get(self: Client, url: str, deadline: until)
               -> result[Response, str] {
        return client_get(self, url, deadline);
    }

    pub fn head(self: Client, url: str, deadline: until)
                -> result[Response, str] {
        return client_head(self, url, deadline);
    }

    pub fn post(self: Client, url: str, content_type: str, body: bytes,
                deadline: until) -> result[Response, str] {
        return client_post(self, url, content_type, body, deadline);
    }

    pub fn idle_count(self: Client) -> int {
        return idle_count(self);
    }

    pub fn h2_count(self: Client) -> int {
        return h2_count(self);
    }

    pub fn enable_http2(self: Client) {
        enable_http2(self);
    }

    pub fn disable_http2(self: Client) {
        disable_http2(self);
    }

    pub fn set_proxy(self: Client, proxy_url: str) {
        set_proxy(self, proxy_url);
    }

    pub fn set_no_proxy(self: Client, no_proxy_list: str) {
        set_no_proxy(self, no_proxy_list);
    }

    pub fn disable_proxy(self: Client) {
        disable_proxy(self);
    }

    pub fn close_idle(self: Client) {
        close_idle(self);
    }

    pub fn enable_cookies(self: Client) {
        enable_cookies(self);
    }

    pub fn clear_cookies(self: Client) {
        clear_cookies(self);
    }

    pub fn set_cookie(self: Client, url: str, line: str) {
        set_cookie(self, url, line);
    }

    pub fn cookies(self: Client, url: str) -> [Cookie] {
        return cookies(self, url);
    }
}

impl Response {
    pub fn header(self: Response, name: str) -> opt[str] {
        return header(self, name);
    }
}

impl StreamResponse {
    pub fn read(self: StreamResponse, deadline: until)
                -> result[opt[bytes], str] {
        return stream_read(self, deadline);
    }

    pub fn read_all(self: StreamResponse, max_bytes: int, deadline: until)
                    -> result[bytes, str] {
        return stream_read_all(self, max_bytes, deadline);
    }

    pub fn close(self: StreamResponse) {
        stream_close(self);
    }

    pub fn header(self: StreamResponse, name: str) -> opt[str] {
        return stream_header(self, name);
    }
}
