// gs is the same list
struct P { x: int, name: str }
gc struct Kid { v: P }
gc struct Hub { p: P, kid: Kid }

fn mk(i: int) -> Hub {
    return Hub { p: P { x: i, name: "p" + i }, kid: Kid { v: P { x: i, name: "k" + i } } };
}

let hs = [mk(1)];
let gs = hs;
let r = &hs[0].p;
gs[0] = mk(2);
println(r.name);
