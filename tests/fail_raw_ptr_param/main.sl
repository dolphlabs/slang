// a ptr[T] to a plain struct, not only to an extern one
struct P { x: int }
fn f(p: ptr[P]) -> int { return p.x; }
println(1);
