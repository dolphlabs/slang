// Which functions C can be given, long callbacks beside other tasks, and
// the check that runs when slangc cannot see who will call one.

link "./cb.c";
import "time";
import "u";

extern struct Ops { step: extern fn(rawptr, i32) -> i32, ctx: rawptr, n: i32 }
extern fn cbg_run(o: ptr[Ops]) -> i32;
extern fn cbg_each(n: i32, f: extern fn(rawptr, i32) -> i32, ctx: rawptr) -> i32;
extern fn cbg_free_with(p: rawptr, f: extern fn(rawptr));
extern fn malloc(n: int) -> rawptr;
extern fn free(p: rawptr);

// ---- a package's, a generic one, one of C's own ----
fn same[T](ctx: rawptr, v: T) -> T { return v; }
println(cbg_each(4, u.three, nullptr));
println(cbg_each(4, same, nullptr));
cbg_free_with(malloc(8), free);

// ---- past the preemption quantum, with other tasks ready to run ----
fn spin(ctx: rawptr, i: i32) -> i32 {
    let s = 0;
    for k in 0..3000000 { s = (s * 31 + k) % 1000003; }
    return (s % 7) as i32;
}
fn spinner() -> i32 { return cbg_each(3, spin, nullptr); }
let hs: [join[i32]] = [];
for i in 0..24 { push(hs, spawn spinner()); }
let first = join_wait(hs[0]) ?? -1;
let same_n = 0;
for h in hs { if (join_wait(h) ?? -1) == first { same_n = same_n + 1; } }
println(same_n);

// ---- through a struct, slangc cannot tell what calls it ----
fn waits(ctx: rawptr, i: i32) -> i32 { time.sleep(1); return 1; }
fn go() -> int {
    let o = Ops { step: waits, ctx: nullptr, n: 3 };
    return cbg_run(&mut o) as int;
}
let r = join_wait(spawn go());
if err_of(r) != "" { println(err_of(r)); }
