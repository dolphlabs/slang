// A client's proxy settings change while other tasks make requests with it.
// The settings are strings: one read without the client's lock could be freed
// by the task that replaced it. Every proxy here is one httpc refuses, so a
// request ends as soon as it has read the settings and nothing is dialled.

import "httpc";
import "strings";
import "time";

fn change(c: httpc.Client, done: chan[int]) {
    for i in 0..4000 {
        httpc.set_proxy(c, "ftp://proxy-" + to_str(i % 9) + ".test:21");
        httpc.set_no_proxy(c, "host-" + to_str(i % 7) + ".test");
    }
    chan_send(done, 0);
}

fn request(c: httpc.Client, done: chan[int]) {
    let odd = 0;
    for _ in 0..4000 {
        let r = httpc.client_get(c, "http://target.test/", until_of(time.mono() + 5000000000));
        guard let _resp = r else let e = err_of(r) {
            if !strings.contains(e, "proxy url must begin") { odd = odd + 1; }
            continue;
        }
        odd = odd + 1;
    }
    chan_send(done, odd);
}

let c = httpc.new_client();
httpc.set_proxy(c, "ftp://proxy-0.test:21");
let done: chan[int] = make_chan(8);
for _ in 0..2 { spawn change(c, done); }
for _ in 0..4 { spawn request(c, done); }
let odd = 0;
for _ in 0..6 { odd = odd + (chan_recv(done) ?? 1); }
println("unexpected answers: " + to_str(odd));
