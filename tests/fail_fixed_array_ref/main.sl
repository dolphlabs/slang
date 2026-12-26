extern struct A { a: [u8; 4] }
fn f(x: &A) { x.a[0] = 1 as u8; }
