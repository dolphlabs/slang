import "fs";
import "time";
import "strings";
import "yaml";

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

let text = to_str(slurp("data/doc.yaml"));
let out = "yaml.to_json ms";
for i in 0..7 {
    let t0 = time.mono();
    guard let j = yaml.to_json(text) else |e| { panic(e); }
    out = out + " " + to_str((time.mono() - t0) / 1000000);
    if i == 0 { println("json bytes " + to_str(len(j))); }
}
println(out);
