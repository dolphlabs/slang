// net.tls_ctx_free frees a context from tls_client_ctx or tls_server_ctx.
// Each connection holds its own reference, so a context can be freed while
// a connection made from it is still open: that connection keeps working
// until tls_close. nullptr is ignored. tests/sanitize.sh runs the TLS
// clients that use it under LeakSanitizer (nats_tls_close).
import "net";
import "time";

fn soon() -> until {
    return until_of(time.mono() + 5000000000);
}

fn serve(lfd: i32, sctx: rawptr) {
    let ar = net.tls_accept(lfd, sctx);
    guard let conn = ar else { return; }
    let rr = net.tls_recv_until(conn, 64, soon());
    guard let b = rr else { net.tls_close(conn); return; }
    net.tls_send_until(conn, b + b"!", soon());
    net.tls_close(conn);
}

for i in 0..50 {
    let r = net.tls_client_ctx("");
    guard let ctx = r else { println("FAIL client ctx"); exit(1); }
    net.tls_ctx_free(ctx);
}
net.tls_ctx_free(nullptr);
println("contexts freed");

let sr = net.tls_server_ctx("tests/tls/cert.pem", "tests/tls/key.pem");
guard let sctx = sr else let e = err_of(sr) { println("FAIL server ctx: " + e); exit(1); }
let lr = net.listen(0);
guard let lfd = lr else { println("FAIL listen"); exit(1); }
let pr = net.port(lfd);
guard let port = pr else { println("FAIL port"); exit(1); }
spawn serve(lfd, sctx);

let cr = net.tls_client_ctx("tests/tls/cert.pem");
guard let cctx = cr else let e = err_of(cr) { println("FAIL client ctx: " + e); exit(1); }
let dr = net.tls_dial_until("localhost", port, cctx, soon());
// the connection keeps the context alive after this
net.tls_ctx_free(cctx);
guard let conn = dr else let e = err_of(dr) { println("FAIL dial: " + e); exit(1); }
net.tls_send_until(conn, b"ping", soon());
let rr = net.tls_recv_until(conn, 64, soon());
guard let reply = rr else let e = err_of(rr) { println("FAIL recv: " + e); exit(1); }
println(to_str(reply));
net.tls_close(conn);
net.tls_ctx_free(sctx);
println("ok");
