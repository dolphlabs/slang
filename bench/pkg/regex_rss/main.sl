import "regex";
import "sql";
import "proc";
import "runtime";
import "time";

// 600 tasks each do one piece of work and then park on a channel, all
// live at once; peak RSS is read while they are all parked.
fn with_regex(ready: chan[int], hold: chan[int]) {
    guard let re = regex.compile("^(GET|POST|PUT) (/[a-z0-9/_-]*) HTTP/1\\.([01])$") else |e| { panic(e); }
    let m = regex.find(re, "GET /api/v1/users HTTP/1.1");
    chan_send(ready, len(m));
    let x = chan_recv(hold);
    regex.free(re);
}

fn with_sql(ready: chan[int], hold: chan[int]) {
    guard let db = sql.open(":memory:") else |e| { panic(e); }
    guard let n = sql.exec(db, "create table t(a int)") else |e| { panic(e); }
    chan_send(ready, n);
    let x = chan_recv(hold);
    sql.close(db);
}

let mode = proc.getenv("MODE") ?? "regex";
let tasks = to_int(proc.getenv("TASKS") ?? "600") ?? 600;
let ready: chan[int] = make_chan(tasks);
let hold: chan[int] = make_chan(tasks);
let base = runtime.stats().rss_bytes;
for i in 0..tasks {
    if mode == "sql" { spawn with_sql(ready, hold); } else { spawn with_regex(ready, hold); }
}
for i in 0..tasks { let r = chan_recv(ready); }
let s = runtime.stats();
println(mode + " tasks " + to_str(tasks) + " rss MB " + to_str(s.rss_bytes / 1048576) + "." + to_str(s.rss_bytes % 1048576 * 10 / 1048576) + " peak MB " + to_str(s.rss_peak_bytes / 1048576) + " base MB " + to_str(base / 1048576));
for i in 0..tasks { chan_send(hold, 1); }
proc.wait_idle();
