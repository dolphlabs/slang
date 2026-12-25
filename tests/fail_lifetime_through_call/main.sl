// A returned call's result borrows what its arguments do.
fn same(x: &int) -> &int { return x; }
fn bad<'a, 'b>(a: &'a int, b: &'b int) -> &'a int { return same(b); }

let a = 1;
let b = 2;
println(*bad(&a, &b));
