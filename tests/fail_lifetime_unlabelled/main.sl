// The return type tells callers to look only at arguments that name 'a, so
// returning b hid from them what the result borrows. It was accepted.
struct P { x: int }
fn pick<'a>(a: &'a P, b: &P) -> &'a P { return b; }

let a = P { x: 1 };
let b = P { x: 2 };
let r = pick(&a, &b);
b.x = 5;
println(r.x);
