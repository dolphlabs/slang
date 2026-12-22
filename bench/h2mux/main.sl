// The http2 multiplexing claim in README.md: four requests whose handler
// takes 500 ms, sent at once over one HTTP/2 connection, against the same
// four one at a time. Run from the repo root (it reads tests/tls/).
import "http";
import "http2";
import "httpc";
import "net";
import "time";

fn slow(req: http.Request, w: http2.ResponseWriter) {
    time.sleep(500000000);
    let _r = w.respond(http.ok_text("done " + req.path));
}

fn serve(lfd: i32, sctx: rawptr, cfg: http2.ServerConfig) {
    let _s = http2.serve_tls_fn(lfd, sctx, cfg, slow);
}

fn one(c: httpc.Client, url: str, dl: until, out: chan[int]) {
    let req = httpc.new_request("GET", url);
    req.ca_path = "tests/tls/cert.pem";
    let rr = c.send(req, dl);
    guard let resp = rr else |e| { println("ERR " + e); chan_send(out, 0); return; }
    chan_send(out, resp.status);
}

guard let sctx = net.tls_server_ctx("tests/tls/cert.pem", "tests/tls/key.pem") else |e| { panic(e); }
guard let lfd = net.listen(0) else |e| { panic(e); }
guard let port = net.port(lfd) else |e| { panic(e); }
spawn serve(lfd, sctx, http2.default_server_config());
let dl = until_of(time.mono() + 30000000000);
let url = "https://localhost:" + to_str(port) + "/x";
let c = httpc.new_client();
c.disable_proxy();
let warm: chan[int] = make_chan(1);
one(c, url, dl, warm);
let w0 = chan_recv(warm);
for round in 0..3 {
    let out: chan[int] = make_chan(4);
    let t0 = time.mono();
    for i in 0..4 { spawn one(c, url, dl, out); }
    let ok = 0;
    for i in 0..4 { if (chan_recv(out) ?? 0) == 200 { ok += 1; } }
    let mux = ((time.mono() - t0) as int) / 1000000;
    let seq: chan[int] = make_chan(4);
    let t1 = time.mono();
    for i in 0..4 { one(c, url, dl, seq); let _s = chan_recv(seq); }
    let serial = ((time.mono() - t1) as int) / 1000000;
    println("4 multiplexed: " + to_str(mux) + " ms (" + to_str(ok) + " ok); one at a time: " + to_str(serial) + " ms; connections " + to_str(c.dials));
}
exit(0);
