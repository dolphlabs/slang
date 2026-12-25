struct P { x: int, name: str }

let a = P { x: 1, name: "a" };
let r = &a;
if true {
    let b = P { x: 2, name: "b" };
    r = &b;
}
println(r.name);
