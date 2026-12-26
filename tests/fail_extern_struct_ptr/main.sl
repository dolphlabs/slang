import "c";
extern struct A { n: i32 }
let p: ptr[A] = c.alloc();
println(p.n);
