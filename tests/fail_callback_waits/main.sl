// A callback cannot wait: C's frames are on the worker's stack.
extern fn cb_each(n: i32, f: extern fn(rawptr, i32) -> i32, ctx: rawptr) -> i32;

fn inner(n: int) -> int { let ch: chan[int] = make_chan(1); return chan_recv(ch) ?? n; }
fn outer(n: int) -> int { if n > 9 { return outer(n - 1); } return inner(n); }
fn on(ctx: rawptr, i: i32) -> i32 { return outer(1) as i32; }
println(cb_each(1, on, nullptr));
