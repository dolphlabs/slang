import "fs";
import "time";
import "strings";
import "xml";

fn slurp(path: str) -> bytes {
    guard let fd = fs.open(path) else |e| { panic(e); }
    let parts: [bytes] = [];
    while true {
        guard let b = fs.read(fd, 1048576) else |e| { panic(e); }
        if len(b) == 0 { break; }
        push(parts, b);
    }
    fs.close(fd);
    return strings.join_bytes(parts, b"");
}

let text = to_str(slurp("data/feed.xml"));
let runs: [duration] = [];
for i in 0..7 {
    let t0 = time.mono();
    guard let doc = xml.parse(text) else |e| { panic(e); }
    let dt = time.mono() - t0;
    push(runs, dt / 1000000);
    if i == 0 { println("children " + to_str(len(doc.children))); }
}
let out = "xml.parse ms";
for r in runs { out = out + " " + to_str(r); }
println(out);
