struct P { x: int, name: str }
gc struct Kid { v: P }
gc struct Hub { p: P, kid: Kid }

fn mk(i: int) -> Hub {
    return Hub { p: P { x: i, name: "p" + i }, kid: Kid { v: P { x: i, name: "k" + i } } };
}
fn of_hub(h: Hub) -> &P { return &h.p; }
fn bad() -> &P {
    let h = mk(1);
    return of_hub(h);
}

println(bad().name);
