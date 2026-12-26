// c.hold keeps counted values; a plain struct is copied.
import "c";
struct P { x: int }
let p = P { x: 1 };
let h = c.hold(p);
