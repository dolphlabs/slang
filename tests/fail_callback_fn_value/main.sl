// A call through a function value counts as one that may wait.
extern fn cb_each(n: i32, f: extern fn(rawptr, i32) -> i32, ctx: rawptr) -> i32;
gc struct Op { run: fn(int) -> int }
fn work(op: Op) -> int { return op.run(2); }
fn one(n: int) -> int { return n; }
fn on(ctx: rawptr, i: i32) -> i32 { return work(Op { run: one }) as i32; }
println(cb_each(1, on, nullptr));
