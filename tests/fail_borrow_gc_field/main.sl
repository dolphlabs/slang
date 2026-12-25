// any code that has h can replace h.kid
struct P { x: int, name: str }
gc struct Kid { v: P }
gc struct Hub { p: P, kid: Kid }

fn mk(i: int) -> Hub {
    return Hub { p: P { x: i, name: "p" + i }, kid: Kid { v: P { x: i, name: "k" + i } } };
}

let h = mk(1);
let r = &h.kid.v;
h.kid = Kid { v: P { x: 2, name: "new" } };
println(r.name);
