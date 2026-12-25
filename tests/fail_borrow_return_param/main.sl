// A by-value parameter is a local of the function: it is gone at return.
struct P { x: int }
fn bad(p: P) -> &int { return &p.x; }

println(*bad(P { x: 1 }));
