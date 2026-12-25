// what h holds by then is this function's to release
struct P { x: int, name: str }
gc struct Kid { v: P }
gc struct Hub { p: P, kid: Kid }

fn mk(i: int) -> Hub {
    return Hub { p: P { x: i, name: "p" + i }, kid: Kid { v: P { x: i, name: "k" + i } } };
}

fn bad(h: Hub) -> &P {
    h = mk(2);
    return &h.p;
}

let h = mk(1);
println(bad(h).name);
