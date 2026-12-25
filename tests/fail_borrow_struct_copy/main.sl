struct Holder<'a> { r: &'a int }

let b = 1;
let h = Holder { r: &b };
let k = h;
b = 2;
println(*k.r);
