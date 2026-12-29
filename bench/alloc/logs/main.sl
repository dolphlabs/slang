// Read two fields of a key=value log line and build a message from them.
import "strings";
fn field(line: str, key: str) -> str {
    for part in strings.split(line, " ") {
        let kv = strings.split(part, "=");
        if len(kv) == 2 && kv[0] == key { return kv[1]; }
    }
    return "";
}
fn describe(line: str, n: int) -> int {
    let level = field(line, "level");
    let who = field(line, "user");
    let row = {"level": level, "user": who, "n": to_str(n)};
    let msg = "[" + row["level"] + "] " + row["user"] + " #" + row["n"];
    return len(msg);
}
let i = 0; let sum = 0;
while i < 200000 { sum = sum + describe("ts=1700000000 level=info user=ada status=200 path=/orders/7", i); i = i + 1; }
println(to_str(sum));
