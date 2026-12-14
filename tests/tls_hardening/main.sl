// Production TLS hardening: session cache/ticket resumption, mTLS safety,
// explicit min/max TLS version & cipher suites, zero-downtime cert hot-reload
// (default PEM + SNI PEM + acme.apply), and OCSP stapling.

import "acme";
import "crypto";
import "fs";
import "net";
import "os";
import "strings";
import "time";
import "x509";

fn must_str(r: result[str, str], what: str) -> str {
    guard let v = r else |e| {
        println("FAIL " + what + ": " + e);
        exit(1);
    }
    return v;
}

fn must_bool(r: result[bool, str], what: str) {
    guard let _v = r else |e| {
        println("FAIL " + what + ": " + e);
        exit(1);
    }
}

fn must_ptr(r: result[rawptr, str], what: str) -> rawptr {
    guard let v = r else |e| {
        println("FAIL " + what + ": " + e);
        exit(1);
    }
    return v;
}

fn write_tmp(path: str, content: str) {
    guard let fd = fs.create(path) else |e| {
        println("FAIL create " + path + ": " + e);
        exit(1);
    }
    let _w = fs.write(fd, to_bytes(content));
    fs.close(fd);
}

fn make_cert(cn: str) -> acme.Certificate {
    let key_pem = must_str(crypto.rsa_generate(2048), "rsa_generate");
    let req = x509.Request {
        common_name: cn,
        dns_names: ["localhost"],
        ip_addrs: ["127.0.0.1"],
    };
    let cert_pem = must_str(x509.self_signed(key_pem, req, 1), "self_signed " + cn);
    return acme.Certificate { chain_pem: cert_pem, key_pem: key_pem, not_after: 0 };
}

fn serve_echo(lfd: i32, sctx: rawptr, count: int) {
    for _i in 0..count {
        let ar = net.tls_accept(lfd, sctx);
        guard let ssl = ar else { continue; }
        let _r = net.tls_recv(ssl, 64);
        let _s = net.tls_send(ssl, b"ok");
        net.tls_close(ssl);
    }
}

fn dial_and_exchange(port: int, cctx: rawptr) -> rawptr {
    let dl = until_of(time.mono() + 5_000_000_000);
    let ssl = must_ptr(net.tls_dial_until("localhost", port, cctx, dl), "tls_dial");
    let _s = net.tls_send(ssl, b"hi");
    // Read response so TLS 1.3 NewSessionTicket is processed before closing.
    let _r = net.tls_recv(ssl, 64);
    return ssl;
}

fn peer_cn(ssl: rawptr) -> str {
    let der = net.tls_peer_certs(ssl);
    let pr = x509.parse_der(der);
    guard let certs = pr else |e| {
        println("FAIL parse_der: " + e);
        exit(1);
    }
    if len(certs) == 0 { return ""; }
    return certs[0].subject;
}

fn read_text(path: str) -> str {
    guard let fd = fs.open(path) else |e| {
        println("FAIL open " + path + ": " + e);
        exit(1);
    }
    let out = b"";
    while true {
        guard let ch = fs.read(fd, 8192) else |e| {
            println("FAIL read " + path + ": " + e);
            exit(1);
        }
        if len(ch) == 0 { break; }
        out = out + ch;
    }
    fs.close(fd);
    return to_str(out);
}

let tmp = os.tmpdir() + "/slang_tls_hardening_" + to_str(os.pid());
let _mk = fs.mkdir(tmp);

// CA-signed leaf cert for v1 (OpenSSL 4.x requires a non-self-signed cert to
// send OCSP staples), plus freshly generated in-memory certs for hot-reload.
let cert_a_path = "tests/tls_hardening/leaf.pem";
let key_a_path = "tests/tls_hardening/leaf.key";
let ca_pem = read_text("tests/tls_hardening/ca.pem");
let cert_a = acme.Certificate {
    chain_pem: read_text(cert_a_path),
    key_pem: read_text(key_a_path),
    not_after: 0,
};
let cert_b = make_cert("v2.localhost");
let cert_sni = make_cert("sni.localhost");

let cert_b_path = tmp + "/b.pem";
let key_b_path = tmp + "/b.key";
let ca_bundle_path = tmp + "/ca.pem";

write_tmp(cert_b_path, cert_b.chain_pem);
write_tmp(key_b_path, cert_b.key_pem);
write_tmp(ca_bundle_path, ca_pem + "\n" + cert_b.chain_pem + "\n" + cert_sni.chain_pem);

// --- 1. Session resumption + OCSP stapling + cert hot-reload ---
let sctx = must_ptr(net.tls_server_ctx(cert_a_path, key_a_path), "server_ctx");
let cctx = must_ptr(net.tls_client_ctx(ca_bundle_path), "client_ctx");
must_bool(net.tls_ctx_session_cache(cctx, 1), "client session cache on");
must_bool(net.tls_ctx_request_ocsp(cctx, 1), "client request ocsp");
let sample_ocsp = b"\x30\x03\x0a\x01\x03";
must_bool(net.tls_ctx_set_ocsp_staple(sctx, sample_ocsp), "server set ocsp");

guard let lfd = net.listen(0) else |e| { println("FAIL listen: " + e); exit(1); }
guard let port = net.port(lfd) else |e| { println("FAIL port: " + e); exit(1); }
spawn serve_echo(lfd, sctx, 7);

// Conn 1: cold handshake, cert A, OCSP staple present.
let s1 = dial_and_exchange(port, cctx);
let r1 = net.tls_reused(s1);
let o1 = net.tls_ocsp_response(s1);
let cn1 = peer_cn(s1);
net.tls_close(s1);
println("c1 reused=" + to_str(r1) + " ocsp=" + to_str(o1 == sample_ocsp) + " v1=" + to_str(strings.contains(cn1, "v1.localhost")));

// Conn 2: resumed session!
let s2 = dial_and_exchange(port, cctx);
let r2 = net.tls_reused(s2);
net.tls_close(s2);
println("c2 reused=" + to_str(r2));

// Disable server session cache + clear OCSP staple.
must_bool(net.tls_ctx_session_cache(sctx, 0), "server session cache off");
must_bool(net.tls_ctx_set_ocsp_staple(sctx, b""), "clear ocsp");

// Conn 3: no resumption, no OCSP staple.
let s3 = dial_and_exchange(port, cctx);
let r3 = net.tls_reused(s3);
let o3 = net.tls_ocsp_response(s3);
net.tls_close(s3);
println("c3 reused=" + to_str(r3) + " ocsp_empty=" + to_str(len(o3) == 0));

// Bad hot-reload (cert B with key A) must fail AND leave cert A intact.
let bad_reload = net.tls_ctx_use_cert_pem(sctx, cert_b.chain_pem, cert_a.key_pem);
let bad_failed = false;
if let _ok = bad_reload { bad_failed = false; } else { bad_failed = true; }
let s4 = dial_and_exchange(port, cctx);
let cn4 = peer_cn(s4);
net.tls_close(s4);
println("bad_reload_rejected=" + to_str(bad_failed) + " still_v1=" + to_str(strings.contains(cn4, "v1.localhost")));

// Zero-downtime default cert hot-reload via acme.apply_default (in-memory PEM).
must_bool(acme.apply_default(sctx, cert_b), "acme.apply_default");
let s5 = dial_and_exchange(port, cctx);
let cn5 = peer_cn(s5);
net.tls_close(s5);
println("reloaded_v2=" + to_str(strings.contains(cn5, "v2.localhost")));

// Zero-downtime SNI hot-reload via acme.apply (in-memory PEM).
must_bool(acme.apply(sctx, ["localhost"], cert_sni), "acme.apply");
let s6 = dial_and_exchange(port, cctx);
let cn6 = peer_cn(s6);
net.tls_close(s6);
println("sni_reloaded=" + to_str(strings.contains(cn6, "sni.localhost")));

// File-based reload_cert.
must_bool(net.tls_ctx_reload_cert(sctx, cert_a_path, key_a_path), "reload_cert");
// Replace SNI with cert_a too so SNI="localhost" serves v1 again.
must_bool(net.tls_ctx_set_sni_pem(sctx, "localhost", cert_a.chain_pem, cert_a.key_pem), "set_sni_pem");
let s7 = dial_and_exchange(port, cctx);
let cn7 = peer_cn(s7);
net.tls_close(s7);
println("file_reloaded_v1=" + to_str(strings.contains(cn7, "v1.localhost")));
net.close(lfd);

// --- 2. mTLS guard: refuses enabling session resumption ---
let mtls_ctx = must_ptr(net.tls_server_ctx(cert_a_path, key_a_path), "mtls_ctx");
must_bool(net.tls_ctx_require_client(mtls_ctx, ca_bundle_path), "require_client");
let mtls_res = net.tls_ctx_session_cache(mtls_ctx, 1);
let mtls_refused = false;
if let _ok = mtls_res { mtls_refused = false; } else |e| {
    mtls_refused = strings.contains(e, "mTLS");
}
println("mtls_resumption_refused=" + to_str(mtls_refused));

// --- 3. Explicit TLS version & cipher suite policy ---
let bad_min = net.tls_ctx_min_version(sctx, "1.0");
let min10_rejected = false;
if let _ok = bad_min { min10_rejected = false; } else { min10_rejected = true; }
println("tls10_rejected=" + to_str(min10_rejected));

let s13 = must_ptr(net.tls_server_ctx(cert_a_path, key_a_path), "s13");
must_bool(net.tls_ctx_min_version(s13, "1.3"), "s13 min 1.3");
must_bool(net.tls_ctx_ciphers(s13, "", "TLS_AES_256_GCM_SHA384"), "s13 cipher");
guard let lfd2 = net.listen(0) else |e| { println("FAIL listen2: " + e); exit(1); }
guard let port2 = net.port(lfd2) else |e| { println("FAIL port2: " + e); exit(1); }
spawn serve_echo(lfd2, s13, 2);

let c13 = must_ptr(net.tls_client_ctx(ca_bundle_path), "c13");
let sc13 = dial_and_exchange(port2, c13);
println("tls13 ver=" + net.tls_version(sc13) + " cipher=" + net.tls_cipher(sc13));
net.tls_close(sc13);

// Client capped at TLS 1.2 must fail against TLS 1.3-only server.
let c12_only = must_ptr(net.tls_client_ctx(ca_bundle_path), "c12_only");
must_bool(net.tls_ctx_max_version(c12_only, "1.2"), "c12 max 1.2");
let dl2 = until_of(time.mono() + 3_000_000_000);
let mismatch = net.tls_dial_until("localhost", port2, c12_only, dl2);
let version_mismatch_failed = false;
if let ssl_bad = mismatch {
    net.tls_close(ssl_bad);
} else {
    version_mismatch_failed = true;
}
println("tls12_vs_tls13_rejected=" + to_str(version_mismatch_failed));
net.close(lfd2);

// Negotiate TLS 1.2 explicitly.
let s12 = must_ptr(net.tls_server_ctx(cert_a_path, key_a_path), "s12");
must_bool(net.tls_ctx_min_version(s12, "1.2"), "s12 min 1.2");
must_bool(net.tls_ctx_max_version(s12, "1.2"), "s12 max 1.2");
guard let lfd3 = net.listen(0) else |e| { println("FAIL listen3: " + e); exit(1); }
guard let port3 = net.port(lfd3) else |e| { println("FAIL port3: " + e); exit(1); }
spawn serve_echo(lfd3, s12, 1);

let sc12 = dial_and_exchange(port3, c12_only);
println("tls12 ver=" + net.tls_version(sc12));
net.tls_close(sc12);
net.close(lfd3);
