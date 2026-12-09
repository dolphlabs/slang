import "http";
import "http2";
import "strings";
import "time";

// Streaming HTTP/1.1 + HTTP/2 reverse proxy backed by `httpc.Client`.
//
// Designed to plug straight into `http2.serve_tls`:
//   http2.serve_tls(lfd, sctx, cfg, proxy, httpc.proxy_serve)
//
// Pools upstream connections (HTTP/1.1 keep-alive and ALPN HTTP/2), strips
// RFC 9110 hop-by-hop headers (including fields named in `Connection`) on
// both request and response, maintains `X-Forwarded-*` headers, and copies
// upstream response chunks straight to the downstream `http2.ResponseWriter`
// with end-to-end backpressure.

pub gc struct ReverseProxy {
    client: Client,
    upstream_scheme: str,
    upstream_host: str,
    upstream_port: int,
    upstream_authority: str,
    upstream_base: str,
    timeout_ns: int,
    ca_path: str,
    proto_hint: str,
}

pub fn new_reverse_proxy_with_client(upstream_url: str, c: Client)
        -> result[ReverseProxy, str] {
    let ur = parse_url(upstream_url);
    guard let u = ur else let e = err_of(ur) {
        return err(e);
    }
    let base = u.path;
    if base == "/" {
        base = "";
    } else {
        while len(base) > 0 && strings.has_suffix(base, "/") {
            base = strings.slice(base, 0, len(base) - 1);
        }
    }
    return ok(ReverseProxy {
        client: c,
        upstream_scheme: u.scheme,
        upstream_host: u.host,
        upstream_port: u.port,
        upstream_authority: host_header(u),
        upstream_base: base,
        timeout_ns: 30000000000,   // 30s
        ca_path: "",
        proto_hint: "https"
    });
}

pub fn new_reverse_proxy(upstream_url: str) -> result[ReverseProxy, str] {
    let c = new_client();
    c.disable_proxy();
    return new_reverse_proxy_with_client(upstream_url, c);
}

fn join_upstream_url(p: ReverseProxy, req_path: str) -> str {
    let tail = req_path;
    if tail == "" {
        tail = "/";
    } else if !strings.has_prefix(tail, "/") && !strings.has_prefix(tail, "?") {
        tail = "/" + tail;
    }
    let joined = p.upstream_base + tail;
    if joined == "" {
        joined = "/";
    }
    return p.upstream_scheme + "://" + p.upstream_authority + joined;
}

fn build_forwarded_headers(p: ReverseProxy, req: http.Request,
                           peer: str) -> map[str]str {
    let pairs = http.header_pairs(req);
    let conn_drops: map[str]bool = {};
    let orig_host = "";
    let orig_xff = "";

    for kv in pairs {
        let nm = kv[0];
        let val = kv[1];
        if nm == "connection" {
            for tok in http.connection_tokens(val) {
                conn_drops[tok] = true;
            }
        } else if nm == "host" && orig_host == "" {
            orig_host = val;
        } else if nm == "x-forwarded-for" {
            if orig_xff == "" {
                orig_xff = val;
            } else {
                orig_xff = orig_xff + ", " + val;
            }
        }
    }

    let out: map[str]str = {};
    for kv in pairs {
        let nm = kv[0];
        let val = kv[1];
        if nm == "host" || nm == "x-forwarded-for" ||
           nm == "x-forwarded-host" || nm == "x-forwarded-proto" {
            continue;
        }
        if has(conn_drops, nm) {
            continue;
        }
        if http.is_hop_by_hop(nm) {
            if nm == "te" && strings.to_lower(trim_ows(val)) == "trailers" {
                out["te"] = "trailers";
            }
            continue;
        }
        if has(out, nm) {
            if nm == "cookie" {
                out[nm] = out[nm] + "; " + val;
            } else {
                out[nm] = out[nm] + ", " + val;
            }
        } else {
            out[nm] = val;
        }
    }

    let clean_peer = trim_ows(peer);
    if clean_peer != "" {
        if orig_xff != "" {
            out["x-forwarded-for"] = orig_xff + ", " + clean_peer;
        } else {
            out["x-forwarded-for"] = clean_peer;
        }
    } else if orig_xff != "" {
        out["x-forwarded-for"] = orig_xff;
    }

    if orig_host != "" {
        out["x-forwarded-host"] = orig_host;
    }

    let proto = p.proto_hint;
    if proto == "" {
        proto = "https";
    }
    out["x-forwarded-proto"] = proto;
    return out;
}

fn copy_response_headers(sr: StreamResponse, w: http2.ResponseWriter) {
    let conn_drops: map[str]bool = {};
    if has(sr.headers, "connection") {
        for tok in http.connection_tokens(sr.headers["connection"]) {
            conn_drops[tok] = true;
        }
    }
    let has_split_cookies = len(sr.set_cookies) > 0;
    for k, v in sr.headers {
        let lk = strings.to_lower(k);
        if http.is_hop_by_hop(lk) || has(conn_drops, lk) {
            continue;
        }
        if lk == "set-cookie" && has_split_cookies {
            continue;
        }
        w.add_header(lk, v);
    }
    if has_split_cookies && !has(conn_drops, "set-cookie") {
        for sc in sr.set_cookies {
            w.add_header("set-cookie", sc);
        }
    }
}

pub fn proxy_serve(p: ReverseProxy, req: http.Request,
                   w: http2.ResponseWriter) {
    let tmo = p.timeout_ns;
    if tmo <= 0 {
        tmo = 30000000000;
    }
    let deadline = until_of(time.mono() + tmo);
    let target_url = join_upstream_url(p, req.path);
    let up_req = new_request(req.method, target_url);
    up_req.max_redirects = 0;
    up_req.ca_path = p.ca_path;
    up_req.headers = build_forwarded_headers(p, req, w.peer_addr());
    up_req.body = req.body;

    let or = p.client.open(up_req, deadline);
    guard let sr = or else let e = err_of(or) {
        let st: i32 = 502;
        let msg = "bad gateway";
        if http2.is_timeout(e) {
            st = 504;
            msg = "gateway timeout";
        }
        let _r = w.respond(http.text_response(st, http.reason_phrase(st),
                                              "text/plain; charset=utf-8",
                                              msg));
        return;
    }

    copy_response_headers(sr, w);
    let whr = w.write_header(sr.status);
    guard let _wh = whr else {
        sr.close();
        return;
    }

    while true {
        let rr = sr.read(deadline);
        guard let opt_chunk = rr else {
            sr.close();
            w.abort();
            return;
        }
        guard let chunk = opt_chunk else {
            sr.close();
            let _f = w.finish();
            return;
        }
        if len(chunk) == 0 {
            continue;
        }
        let wr = w.write(chunk);
        guard let _nw = wr else {
            sr.close();
            return;
        }
    }
}

impl ReverseProxy {
    pub fn serve(self: ReverseProxy, req: http.Request,
                 w: http2.ResponseWriter) {
        proxy_serve(self, req, w);
    }
}
