// The fields of a plain struct through a raw pointer, inside unsafe.
struct P { x: int, name: str }

fn bump(p: *mut P) { unsafe { p.x += 1; } }

let v = P { x: 4, name: "four" };
let p: *mut P = &mut v;
unsafe {
    println(p.x);
    p.x = 9;
    println(p.name);
}
bump(p);
println(v.x);
