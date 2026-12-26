// A str from an extern fn is slang's own copy: C may overwrite, free or
// share the buffer it returned. NULL is `none` when the extern fn is
// declared to return opt[str].

link "slffi";

extern fn sl_ffi_shared_buf(n: i32) -> str;
extern fn sl_ffi_tls_buf(n: i32) -> str;
extern fn sl_ffi_after(s: str, n: i32) -> str;
extern fn sl_ffi_maybe_str(yes: i32) -> opt[str];

// one static buffer, two calls: the first result must not change
let a = sl_ffi_shared_buf(1);
let b = sl_ffi_shared_buf(2);
println(a + ", " + b);

// a pointer into an argument that is freed after the call
let xs: [str] = [];
for i in 0..200 {
    let s = "skip-" + to_str(i);
    push(xs, sl_ffi_after(s, 5));
}
let bad = 0;
for i, x in xs {
    if x != to_str(i) { bad += 1; }
}
println("wrong: ${bad}");

println(sl_ffi_maybe_str(1) ?? "missing");
println(sl_ffi_maybe_str(0) ?? "missing");

// a thread-local buffer: the task may resume on another thread, and other
// tasks reuse this one's
fn worker(id: int) -> int {
    let kept: [str] = [];
    for i in 0..500 {
        push(kept, sl_ffi_tls_buf((id * 1000 + i) as i32));
    }
    let wrong = 0;
    for i, s in kept {
        if s != "task " + to_str(id * 1000 + i) { wrong += 1; }
    }
    return wrong;
}
let hs: [join[int]] = [];
for id in 0..8 { push(hs, spawn worker(id)); }
let wrong = 0;
for h in hs { wrong += join_wait(h) ?? 1000; }
println("wrong: ${wrong}");

// through a function value and through spawn
fn via(f: fn(i32) -> opt[str], n: i32) -> str { return f(n) ?? "missing"; }
println(via(sl_ffi_maybe_str, 0));
let first: fn(i32) -> str = sl_ffi_shared_buf;
let c = first(3);
let d = join_wait(spawn sl_ffi_shared_buf(4)) ?? "failed";
println(c + ", " + d);
