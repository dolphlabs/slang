// r = same(r) still borrows h
struct P { x: int, name: str }
gc struct Kid { v: P }
gc struct Hub { p: P, kid: Kid }

fn mk(i: int) -> Hub {
    return Hub { p: P { x: i, name: "p" + i }, kid: Kid { v: P { x: i, name: "k" + i } } };
}
fn same(r: &P) -> &P { return r; }

let h = mk(1);
let r = &h.p;
r = same(r);
h = mk(2);
println(r.name);
