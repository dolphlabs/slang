// slang does not call C function pointers.
extern struct Ops { step: extern fn(i32) -> i32 }
fn run(o: Ops) -> i32 { return o.step(1); }
fn one(i: i32) -> i32 { return i; }
println(run(Ops { step: one }));
