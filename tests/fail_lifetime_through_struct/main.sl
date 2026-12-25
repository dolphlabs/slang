// A reference read back out of a struct borrows what was put in.
struct Holder<'a> { r: &'a int }
fn bad<'a>(a: &'a int, b: &int) -> &'a int {
    let h = Holder { r: b };
    let r = h.r;
    return r;
}

let a = 1;
let b = 2;
println(*bad(&a, &b));
