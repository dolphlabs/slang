// What the checks on returned references must keep accepting.
struct P { x: int, s: str }
struct Q { p: P }
struct Holder<'a> { r: &'a P }
gc struct Hub { p: P }

fn same(p: &P) -> &P { return p; }
fn first<'z>(p: &'z P, q: &P) -> &'z P { return p; }
impl P { fn me(self: &P) -> &P { return self; } }

// no lifetimes: the result may borrow either
fn either(a: &P, b: &P, c: bool) -> &P {
    if c { return a; }
    return b;
}

fn through_calls<'a>(a: &'a P, b: &P) -> &'a P {
    let r = first(a, b);
    let t = same(r);
    return t.me();
}

// r pointed at b, but not when it is returned
fn reassigned<'a>(a: &'a P, b: &P) -> &'a P {
    let r = b;
    println(r.s);
    r = a;
    return r;
}

fn field<'a>(q: &'a Q, b: &P) -> &'a P { return &q.p; }

fn out_of<'b>(h: &'b Holder) -> &'b P {
    let r = h.r;
    return r;
}

fn held(h: Holder) -> &P { return h.r; }
fn hold(p: &P) -> Holder { return Holder { r: p }; }
fn of_hub(h: Hub) -> &P { return &h.p; }
fn read(a: &P) -> int { let r = a; return r.x; }

let a = P { x: 1, s: "a" };
let b = P { x: 2, s: "b" };
println(either(&a, &b, false).s + through_calls(&a, &b).s);
println(reassigned(&a, &b).s);
let q = Q { p: P { x: 3, s: "q" } };
println(field(&q, &b).s);

let h = hold(&b);
println(out_of(&h).s + held(h).s);
b.x = 5; // h is not used again, so b is free
println(read(&b));

// the result borrows a alone, so b can change while it is in use
let r = first(&a, &b);
b.x = 6;
println(r.x + b.x);
let hub = Hub { p: P { x: 9, s: "hub" } };
println(of_hub(hub).x);
