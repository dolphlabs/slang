import "fs";
import "time";
import "strings";
import "csv";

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

fn show(name: str, runs: [duration]) {
    let out = name + " ms";
    for r in runs { out = out + " " + to_str(r / 1000000); }
    println(out);
}

let data = slurp("data/data.csv");
let text = to_str(data);
let stream: [duration] = [];
let whole: [duration] = [];
for i in 0..7 {
    let t0 = time.mono();
    let rd = csv.new_reader(csv.options());
    csv.feed(rd, data);
    csv.end(rd);
    let n = 0;
    while true {
        guard let got = csv.next(rd) else |e| { panic(e); }
        guard let row = got else { break; }
        n += len(row);
    }
    push(stream, time.mono() - t0);
    if i == 0 { println("fields " + to_str(n)); }
    let t1 = time.mono();
    guard let rows = csv.parse(text) else |e| { panic(e); }
    push(whole, time.mono() - t1);
    if i == 0 { println("rows " + to_str(len(rows))); }
}
show("csv stream", stream);
show("csv.parse", whole);
