// The task parks during a blocking call, so another task may replace the
// field an argument was read from. The call holds the value it was given.
// Not in tests/race.sh: the two tasks share `b` with no lock, on purpose.

link "slffi";
import "time";

blocking extern fn sl_ffi_slow_len(s: str, ms: i32) -> i32;

gc struct Box { s: str }
// made at run time: a constant is never freed
fn ks(n: int) -> str {
    let s = "";
    for i in 0..n { s = s + "k"; }
    return s;
}
fn replace(b: Box) {
    time.sleep(10000000);
    b.s = "gone";
    for i in 0..1000 { let _junk = "zzzzzzzzzz" + to_str(i); }
}
fn read(b: Box) -> i32 { return sl_ffi_slow_len(b.s, 40); }
let short = 0;
for i in 0..5 {
    let b = Box { s: ks(10) };
    let r = spawn read(b);
    spawn replace(b);
    if (join_wait(r) ?? 0) != 10 { short += 1; }
}
println("wrong: ${short}");
