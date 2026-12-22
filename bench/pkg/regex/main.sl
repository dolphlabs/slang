import "regex";
import "time";
import "strings";

let pat = "^(GET|POST|PUT) (/[a-z0-9/_-]*) HTTP/1\\.([01])$";
guard let re = regex.compile(pat) else |e| { panic(e); }
let subject = "GET /api/v1/users HTTP/1.1";
let n = 200000;
for round in 0..3 {
    let t0 = time.mono();
    let hits = 0;
    for i in 0..n {
        let m = regex.find(re, subject);
        if len(m) > 0 { hits += 1; }
    }
    let dt = (time.mono() - t0) as int;
    let t1 = time.mono();
    for i in 0..n {
        if regex.is_match(re, subject) { hits += 1; }
    }
    let dt2 = (time.mono() - t1) as int;
    println("find/sec " + to_str(n * 1000000000 / dt) + "  is_match/sec " + to_str(n * 1000000000 / dt2) + " hits " + to_str(hits));
}
guard let evil = regex.compile("(a+)+$") else |e| { panic(e); }
let hostile = strings.repeat("a", 30) + "!";
let t2 = time.mono();
let m2 = regex.find(evil, hostile);
println("hostile ns " + to_str((time.mono() - t2) as int) + " found " + to_str(len(m2) > 0));
