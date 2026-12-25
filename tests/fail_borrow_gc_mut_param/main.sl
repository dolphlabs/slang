// f may be given a field, which other code can replace
struct P { x: int, name: str }
gc struct Kid { v: P }
gc struct Hub { p: P, kid: Kid }

fn mk(i: int) -> Hub {
    return Hub { p: P { x: i, name: "p" + i }, kid: Kid { v: P { x: i, name: "k" + i } } };
}

fn f(h: &mut Hub) {
    let r = &h.p;
    *h = mk(2);
    println(r.name);
}

let h = mk(1);
f(&mut h);
