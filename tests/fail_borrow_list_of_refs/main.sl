struct P { x: int, name: str }
gc struct Kid { v: P }
gc struct Hub { p: P, kid: Kid }

fn mk(i: int) -> Hub {
    return Hub { p: P { x: i, name: "p" + i }, kid: Kid { v: P { x: i, name: "k" + i } } };
}

let h = mk(1);
let k = mk(2);
let rs = [&k.p];
push(rs, &h.p);
h = mk(3);
println(rs[1].name);
