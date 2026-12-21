import "regex";
import "time";

fn worker(n: int, done: chan[int]) {
    guard let re = regex.compile("^(GET|POST|PUT) (/[a-z0-9/_-]*) HTTP/1\\.([01])$") else |e| { panic(e); }
    let hits = 0;
    for i in 0..n {
        if len(regex.find(re, "GET /api/v1/users HTTP/1.1")) > 0 { hits += 1; }
    }
    regex.free(re);
    chan_send(done, hits);
}

let tasks = 16;
let per = 200000;
for round in 0..3 {
    let done: chan[int] = make_chan(tasks);
    let t0 = time.mono();
    for i in 0..tasks { spawn worker(per, done); }
    let total = 0;
    for i in 0..tasks { total += chan_recv(done) ?? 0; }
    let dt = (time.mono() - t0) as int;
    println("16 tasks find/sec " + to_str(total * 1000000000 / dt));
}
