// `blocking extern fn`: the call runs on a thread of its own while the
// task parks, so slow C calls hold up no other task.

link "slffi";
import "time";
import "fast";

blocking extern fn sl_ffi_slow(ms: i32, out: ptr[i32]) -> i32;
blocking extern fn sl_ffi_slow_len(s: str, ms: i32) -> i32;
blocking extern fn sl_ffi_tls_buf(n: i32) -> str;
blocking extern fn sl_ffi_maybe_str(yes: i32) -> opt[str];
extern fn sl_ffi_slow_most() -> i32;

// ---- the result, and a pointer into the parked task's stack ----
let out: i32 = 0;
println(sl_ffi_slow(5, &mut out));
println(out);

// ---- 64 calls of 200 ms: a short sleep elsewhere is not held up ----
fn slow(ms: i32) -> i32 {
    let got: i32 = 0;
    let r = sl_ffi_slow(ms, &mut got);
    if got != ms { return -1; }
    return r;
}
let hs: [join[i32]] = [];
for i in 0..64 { push(hs, spawn slow(200)); }
time.sleep(20000000);
let t0 = time.mono();
time.sleep(5000000);
let ms = ((time.mono() - t0) as int) / 1000000;
if ms < 100 { println("sleep was prompt"); } else { println("held up ${ms} ms"); }
let bad = 0;
for h in hs { if (join_wait(h) ?? 0) != 201 { bad += 1; } }
println("wrong: ${bad}");
println(sl_ffi_slow_most() >= 32);

// ---- returned strings, many quick calls ----
fn quick(id: int) -> int {
    let wrong = 0;
    for i in 0..200 {
        let n = id * 1000 + i;
        if sl_ffi_tls_buf(n as i32) != "task " + to_str(n) { wrong += 1; }
    }
    return wrong;
}
let qs: [join[int]] = [];
for id in 0..8 { push(qs, spawn quick(id)); }
let wrong = 0;
for q in qs { wrong += join_wait(q) ?? 1000; }
println("wrong: ${wrong}");
println(sl_ffi_maybe_str(0) ?? "missing");

// ---- a function value, spawn, and a package that declares it plain ----
let f: fn(i32, ptr[i32]) -> i32 = sl_ffi_slow;
println(f(1, &mut out));
println(join_wait(spawn sl_ffi_slow_len("kkk", 1)) ?? -1);
println(fast.slow_len("kk"));

// `blocking` is still free as a name
let blocking = 7;
blocking = blocking + 1;
println(blocking);
