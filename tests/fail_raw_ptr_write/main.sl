// p.x = .. writes through p, as *p = .. does
struct P { x: int }
let v = P { x: 4 };
let p: *mut P = &mut v;
p.x = 9;
println(v.x);
