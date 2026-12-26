// A library for C, Python and Go: every way a value crosses, errors,
// panics, waiting, and deep recursion.
import "time";
import "strings";
import "json";

link "./each.c";
extern fn each_n(n: i32, f: extern fn(i32, rawptr), ctx: rawptr);

let TAX = 20;

extern struct Line { price: i64, qty: i32, tag: [u8; 4] }
struct Quote { sku: str, total: int }

// One that returns a result: an error, or a panic, is the caller's to read.
extern fn price_quote(sku: str, qty: int) -> result[int, str] {
    if qty < 1 { return err("qty must be positive"); }
    if sku == "boom" { panic("no such sku: " + sku); }
    return ok(qty * 1999);
}

extern fn price_json(sku: str, qty: int) -> result[str, str] {
    guard let total = price_quote(sku, qty) else |e| { return err("quote: " + e); }
    return ok(json.encode(Quote { sku: sku, total: total }));
}

extern fn price_reverse(data: bytes) -> result[bytes, str] {
    if len(data) == 0 { return err("nothing to reverse"); }
    let out: [int] = [];
    for b in data { push(out, b); }
    let r = to_bytes(strings.repeat("x", len(data)));
    for i in 0..len(out) { r[i] = out[len(out) - 1 - i]; }
    return ok(r);
}

extern fn price_label(name: str) -> str { return "<" + strings.trim(name) + ">"; }
extern fn price_tax(amount: float) -> float { return amount * (TAX as float) / 100.0; }
extern fn price_ok(flag: bool, small: u8) -> bool { return flag && small > 3; }
extern fn price_reset() { }

extern fn price_line(l: Line, extra: ptr[Line]) -> Line {
    l.price = l.price * (l.qty as i64);
    unsafe { l.price = l.price + (*extra).price; }
    l.tag[0] = 90;
    return l;
}

extern fn price_each(n: i32, f: extern fn(i32, rawptr), ctx: rawptr) -> i32 {
    each_n(n, f, ctx);
    return n;
}

// Tasks, channels and timers, as in any program.
fn work(n: int, out: chan[int]) { time.sleep(1000000); chan_send(out, n * n); }
extern fn price_parallel(n: int) -> int {
    let out: chan[int] = make_chan(4);
    for i in 0..n { spawn work(i, out); }
    let sum = 0;
    for i in 0..n { sum = sum + (chan_recv(out) ?? 0); }
    return sum;
}

fn deep(n: int, s: str) -> int { if n == 0 { return len(s); } return deep(n - 1, s) + 1; }
extern fn price_deep(n: int) -> int { return deep(n, "x"); }

fn spin(ms: int) -> int {
    let t = time.mono(); let n = 0;
    while (time.mono() - t) as int < ms * 1000000 { n = n + 1; }
    return n;
}
extern fn price_spin(ms: int) -> bool { return spin(ms) > 0; }

extern fn price_abort(n: int) -> int { let xs = [1]; return xs[n]; }
