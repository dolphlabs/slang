// the caller only knows to keep h
struct P { x: int, name: str }
gc struct Kid { v: P }
gc struct Hub { p: P, kid: Kid }

fn mk(i: int) -> Hub {
    return Hub { p: P { x: i, name: "p" + i }, kid: Kid { v: P { x: i, name: "k" + i } } };
}

fn of_kid(h: Hub) -> &P { return &h.kid.v; }

let h = mk(1);
println(of_kid(h).name);
