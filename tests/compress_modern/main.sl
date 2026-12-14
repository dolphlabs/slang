// Modern wire compression (zstd, brotli, lz4): one-shot, streaming,
// bounded decompression limits, and HTTP/httpc Content-Encoding negotiation.

import "compress";
import "http";
import "httpc";
import "net";
import "strings";
import "time";

fn must_bytes(r: result[bytes, str], what: str) -> bytes {
    guard let v = r else |e| {
        println("FAIL " + what + ": " + e);
        exit(1);
    }
    return v;
}

fn must_ptr(r: result[rawptr, str], what: str) -> rawptr {
    guard let v = r else |e| {
        println("FAIL " + what + ": " + e);
        exit(1);
    }
    return v;
}

fn expect_err(r: result[bytes, str], substr: str, what: str) {
    if let _v = r {
        println("FAIL " + what + ": expected error containing '" + substr + "'");
        exit(1);
    } else |e| {
        if !strings.contains(e, substr) {
            println("FAIL " + what + ": got [" + e + "] want substr [" + substr + "]");
            exit(1);
        }
    }
}

let payload = to_bytes(strings.repeat("slang wire compression benchmark payload 0123456789\n", 40));
let plen = len(payload);

// --- 1. Zstandard: one-shot, bomb guard, streaming ---
let z1 = must_bytes(compress.zstd(payload), "zstd");
let z1_plain = must_bytes(compress.unzstd(z1, plen), "unzstd exact");
assert(z1_plain == payload && len(z1) < plen);
expect_err(compress.unzstd(z1, plen - 1), "limit", "unzstd bomb");
expect_err(compress.unzstd(b"not-zstd", 1024), "unzstd", "unzstd corrupt");

let zw = must_ptr(compress.zstd_writer(3), "zstd_writer");
let zc1 = must_bytes(compress.zstd_write(zw, payload[0..500]), "zstd_write 1");
let zc2 = must_bytes(compress.zstd_flush(zw), "zstd_flush");
let zc3 = must_bytes(compress.zstd_write(zw, payload[500..plen]), "zstd_write 2");
let zc4 = must_bytes(compress.zstd_finish(zw), "zstd_finish");
let zstream = zc1 + zc2 + zc3 + zc4;
let zr = must_ptr(compress.zstd_reader(plen), "zstd_reader");
let zr1 = must_bytes(compress.zstd_read(zr, zstream[0..len(zstream) / 2]), "zstd_read 1");
let zr2 = must_bytes(compress.zstd_read(zr, zstream[len(zstream) / 2..len(zstream)]), "zstd_read 2");
compress.zstd_reader_close(zr);
assert(zr1 + zr2 == payload);

let zr_bomb = must_ptr(compress.zstd_reader(100), "zstd_reader bomb");
expect_err(compress.zstd_read(zr_bomb, zstream), "limit", "zstd_read bomb");
compress.zstd_reader_close(zr_bomb);
println("zstd=ok");

// --- 2. Brotli: one-shot, bomb guard, streaming ---
let b1 = must_bytes(compress.brotli(payload), "brotli");
let b1_plain = must_bytes(compress.unbrotli(b1, plen), "unbrotli exact");
assert(b1_plain == payload && len(b1) < plen);
expect_err(compress.unbrotli(b1, plen - 1), "limit", "unbrotli bomb");

let bw = must_ptr(compress.brotli_writer(5), "brotli_writer");
let bc1 = must_bytes(compress.brotli_write(bw, payload[0..600]), "brotli_write 1");
let bc2 = must_bytes(compress.brotli_flush(bw), "brotli_flush");
let bc3 = must_bytes(compress.brotli_write(bw, payload[600..plen]), "brotli_write 2");
let bc4 = must_bytes(compress.brotli_finish(bw), "brotli_finish");
let bstream = bc1 + bc2 + bc3 + bc4;
let br = must_ptr(compress.brotli_reader(plen), "brotli_reader");
let br1 = must_bytes(compress.brotli_read(br, bstream[0..len(bstream) / 2]), "brotli_read 1");
let br2 = must_bytes(compress.brotli_read(br, bstream[len(bstream) / 2..len(bstream)]), "brotli_read 2");
compress.brotli_reader_close(br);
assert(br1 + br2 == payload);
println("brotli=ok");

// --- 3. LZ4 Frame: one-shot, bomb guard, streaming ---
let l1 = must_bytes(compress.lz4(payload), "lz4");
let l1_plain = must_bytes(compress.unlz4(l1, plen), "unlz4 exact");
assert(l1_plain == payload && len(l1) < plen);
expect_err(compress.unlz4(l1, plen - 1), "limit", "unlz4 bomb");

let lw = must_ptr(compress.lz4_writer(0), "lz4_writer");
let lc1 = must_bytes(compress.lz4_write(lw, payload[0..700]), "lz4_write 1");
let lc2 = must_bytes(compress.lz4_flush(lw), "lz4_flush");
let lc3 = must_bytes(compress.lz4_write(lw, payload[700..plen]), "lz4_write 2");
let lc4 = must_bytes(compress.lz4_finish(lw), "lz4_finish");
let lstream = lc1 + lc2 + lc3 + lc4;
let lr = must_ptr(compress.lz4_reader(plen), "lz4_reader");
let lr1 = must_bytes(compress.lz4_read(lr, lstream[0..len(lstream) / 2]), "lz4_read 1");
let lr2 = must_bytes(compress.lz4_read(lr, lstream[len(lstream) / 2..len(lstream)]), "lz4_read 2");
compress.lz4_reader_close(lr);
assert(lr1 + lr2 == payload);
println("lz4=ok");

// --- 4. HTTP Accept-Encoding negotiation ---
assert(http.negotiate_encoding("gzip, br, zstd") == "zstd");
assert(http.negotiate_encoding("gzip, br;q=0.8, zstd;q=0") == "gzip");
assert(http.negotiate_encoding("br;q=0.9, gzip;q=0.5") == "br");
assert(http.negotiate_encoding("identity") == "");
assert(http.negotiate_encoding("*;q=0.5, zstd;q=0") == "br");
println("negotiate=ok");

// --- 5. End-to-end HTTP server + httpc zstd & br ---
fn serve_compressed(lfd: i32, body: bytes) {
    for _i in 0..3 {
        let ar = net.accept(lfd);
        guard let fd = ar else { return; }
        let dl = until_of(time.mono() + 5_000_000_000);
        let raw = net.recv_until(fd, 8192, dl) ?? b"";
        if let req = http.parse(raw) {
            let base_resp = http.text_response_bytes(200, "OK", "text/plain", body);
            let resp = base_resp;
            if req.path == "/force-br" {
                let br_bytes = compress.brotli(body) ?? body;
                resp = http.Response {
                    status: 200,
                    status_text: "OK",
                    content_type: "text/plain",
                    location: "",
                    extra: ["Content-Encoding: br", "Vary: Accept-Encoding"],
                    body: br_bytes,
                };
            } else {
                let enc = http.negotiate_encoding(http.header_or(req, "accept-encoding", ""));
                let encoded = b"";
                if enc == "zstd" {
                    if let b = compress.zstd(base_resp.body) { encoded = b; }
                } else if enc == "br" {
                    if let b = compress.brotli(base_resp.body) { encoded = b; }
                } else if enc == "gzip" {
                    if let b = compress.gzip(base_resp.body) { encoded = b; }
                }
                resp = http.with_encoded_body(base_resp, enc, encoded);
            }
            let _ = net.send(fd, http.serialize(resp));
        }
        net.close(fd);
    }
}

guard let lfd = net.listen(0) else |e| { println("FAIL listen: " + e); exit(1); }
guard let port = net.port(lfd) else |e| { println("FAIL port: " + e); exit(1); }
spawn serve_compressed(lfd, payload);

let cli = httpc.new_client();
let dl = until_of(time.mono() + 5_000_000_000);
let base_url = "http://127.0.0.1:" + to_str(port);

// Default httpc advertises "zstd, br, gzip, deflate" -> server picks zstd -> httpc decodes!
guard let r_zstd = httpc.client_get(cli, base_url + "/auto", dl) else |e| { println("FAIL auto: " + e); exit(1); }
assert(r_zstd.body == payload);
assert((httpc.header(r_zstd, "content-encoding") ?? "") == "");

// Server forces br -> default httpc transparently decodes br!
guard let r_br = httpc.client_get(cli, base_url + "/force-br", dl) else |e| { println("FAIL force-br: " + e); exit(1); }
assert(r_br.body == payload);
assert((httpc.header(r_br, "content-encoding") ?? "") == "");

// Caller explicitly sets Accept-Encoding: br -> httpc leaves raw br bytes intact!
let req_raw = httpc.new_request("GET", base_url + "/explicit");
req_raw.headers["Accept-Encoding"] = "br";
guard let r_raw = httpc.client_send(cli, req_raw, dl) else |e| { println("FAIL explicit: " + e); exit(1); }
assert((httpc.header(r_raw, "content-encoding") ?? "") == "br");
assert(must_bytes(compress.unbrotli(r_raw.body, plen), "manual unbrotli") == payload);

net.close(lfd);
println("http_httpc=ok");
