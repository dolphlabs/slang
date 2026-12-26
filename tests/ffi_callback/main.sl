// slang functions that C calls: `extern fn(..)`, c.hold, c.get, c.drop.

link "./cb.c";
import "c";
import "time";

extern struct Pt { x: float, y: float }
extern struct Ops { step: extern fn(rawptr, i32) -> i32, ctx: rawptr, n: i32 }

extern fn cb_each(n: i32, f: extern fn(rawptr, i32) -> i32, ctx: rawptr) -> i32;
extern fn cb_ops_run(o: ptr[Ops]) -> i32;
extern fn cb_map(p: Pt, f: extern fn(Pt, f32, u8) -> Pt, n: i32) -> float;
extern fn cb_names(f: extern fn(rawptr, rawptr), ctx: rawptr);
extern fn cb_sort(v: ptr[i64], n: i32, cmp: extern fn(ptr[i64], ptr[i64]) -> i32) -> i32;
blocking extern fn cb_threads(k: i32, n: i32, f: extern fn(rawptr, i32) -> i32, ctx: rawptr) -> i32;

gc struct Rows { names: [str], total: int }

fn twice(ctx: rawptr, i: i32) -> i32 { return i + i; }

fn add(ctx: rawptr, i: i32) -> i32 {
    let r: Rows = c.get(ctx);
    r.total = r.total + (i as int);
    push(r.names, "n" + to_str(i));
    return 1;
}

fn on_name(ctx: rawptr, p: rawptr) {
    let names: [str] = c.get(ctx);
    push(names, c.str(p) ?? "(none)");
}

fn shift(p: Pt, by: f32, k: u8) -> Pt {
    return Pt { x: p.x + by, y: p.y + (k as float) };
}

fn by_value(a: ptr[i64], b: ptr[i64]) -> i32 {
    unsafe {
        if *a < *b { return -1; }
        if *a > *b { return 1; }
    }
    return 0;
}

// ---- during the call ----
println(cb_each(5, twice, nullptr));
let rows = Rows { names: [], total: 0 };
let h = c.hold(rows);
println(cb_each(4, add, h));
println(rows.total);
println(inspect(rows.names));

// ---- structs by value, no result, C's strings ----
println(cb_map(Pt { x: 1.0, y: 2.0 }, shift, 3));
let names: [str] = [];
let nh = c.hold(names);
cb_names(on_name, nh);
c.drop(nh);
println(inspect(names));

// ---- qsort ----
extern fn calloc(n: i64, size: i64) -> ptr[i64];
extern fn free(p: rawptr);
let xs = calloc(5, 8);
unsafe {
    for i in 0..5 { *(xs + i) = ((i * 7 + 3) % 5) as i64; }
    cb_sort(xs, 5, by_value);
    for i in 0..5 { println(*(xs + i)); }
}
free(xs);

// ---- in a struct's field, and left out ----
let ops = Ops { step: add, ctx: h, n: 3 };
println(cb_ops_run(&mut ops));
ops.step = nullptr;
println(cb_ops_run(&mut ops));
ops.step = twice;
println(cb_ops_run(&mut ops));

// ---- nested: a callback whose C call calls back ----
fn nest(ctx: rawptr, i: i32) -> i32 { return cb_each(i, twice, nullptr); }
println(cb_each(5, nest, nullptr));

// ---- from C's own threads: a task each, which may wait ----
gc struct Work { ch: chan[int], mu: mutex, sum: int }
fn work(ctx: rawptr, i: i32) -> i32 {
    let w: Work = c.get(ctx);
    time.sleep(1000000);
    mutex_lock(w.mu);
    w.sum = w.sum + (i as int);
    mutex_unlock(w.mu);
    chan_send(w.ch, i as int);
    return 1;
}
fn drain(ch: chan[int], n: int) -> int {
    let sum = 0;
    for i in 0..n { sum = sum + (chan_recv(ch) ?? 0); }
    return sum;
}
let w = Work { ch: make_chan(1), mu: make_mutex(), sum: 0 };
let wh = c.hold(w);
let d = spawn drain(w.ch, 80);
println(cb_threads(8, 10, work, wh));
println(join_wait(d) ?? -1);
println(w.sum);
c.drop(wh);
c.drop(h);

fn report(r: result[int, str]) {
    guard let n = r else let e = err_of(r) { println(e); return; }
    println("no panic: " + to_str(n));
}

// ---- a panic waits for C to return, and the rest of the calls are skipped ----
let ran = [0];
fn mark(xs: [int]) { push(xs, 100); }
fn bad(ctx: rawptr, i: i32) -> i32 {
    let ran: [int] = c.get(ctx);
    let label = "call " + to_str(i);
    defer mark(ran);
    ran[0] = ran[0] + 1;
    if i == 2 { panic("bad " + label); }
    return 1;
}
fn call_bad(h: rawptr) -> int {
    let keep = ["kept " + to_str(1)];
    let n = cb_each(6, bad, h);
    return (n as int) + len(keep);
}
let rh = c.hold(ran);
report(join_wait(spawn call_bad(rh)));
println(inspect(ran));

// ---- on C's thread a panic is reported, and C gets zero ----
println(cb_threads(1, 6, bad, rh));
println(inspect(ran));

// ---- a handle is checked ----
fn stale(h: rawptr) -> int { let r: Rows = c.get(h); return r.total; }
report(join_wait(spawn stale(rh)));
c.drop(rh);
report(join_wait(spawn stale(rh)));
report(join_wait(spawn stale(nullptr)));
