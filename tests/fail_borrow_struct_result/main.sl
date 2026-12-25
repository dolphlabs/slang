// A returned struct that holds a reference borrows the arguments too.
struct Holder<'a> { r: &'a int }
fn hold(n: &int) -> Holder { return Holder { r: n }; }

let b = 1;
let h = hold(&b);
b = 2;
println(*h.r);
