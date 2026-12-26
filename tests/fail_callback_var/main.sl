// A function value has no C entry function.
extern fn cb_each(n: i32, f: extern fn(rawptr, i32) -> i32, ctx: rawptr) -> i32;
fn on(ctx: rawptr, i: i32) -> i32 { return 1; }
let f = on;
println(cb_each(1, f, nullptr));
