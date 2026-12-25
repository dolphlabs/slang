// the reference comes back from a call given the object
struct P { x: int, name: str }
gc struct Kid { v: P }
gc struct Hub { p: P, kid: Kid }

fn mk(i: int) -> Hub {
    return Hub { p: P { x: i, name: "p" + i }, kid: Kid { v: P { x: i, name: "k" + i } } };
}
fn of_hub(h: Hub) -> &P { return &h.p; }

let h = mk(1);
let r = of_hub(h);
h = mk(2);
println(r.name);
