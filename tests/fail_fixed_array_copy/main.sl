// the element read out of a list is a copy: the store would be lost
import "c";
extern struct A { a: [u8; 4] }
let a: A = c.zero();
let xs = [a];
xs[0].a[1] = 3 as u8;
