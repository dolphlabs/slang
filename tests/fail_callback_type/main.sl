// C would call it with other arguments than it takes.
extern fn cb_each(n: i32, f: extern fn(rawptr, i32) -> i32, ctx: rawptr) -> i32;
fn on(ctx: rawptr, i: int) -> i32 { return 1; }
println(cb_each(1, on, nullptr));
