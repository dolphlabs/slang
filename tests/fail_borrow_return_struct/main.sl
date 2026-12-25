struct Holder<'a> { r: &'a int }
fn bad() -> Holder {
    let n = 1;
    return Holder { r: &n };
}

let h = bad();
println(*h.r);
