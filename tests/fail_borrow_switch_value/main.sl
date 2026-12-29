fn grow(s: &mut str) -> int {
    *s = *s + "x";
    return len(*s);
}

fn pick(n: int) -> int {
    let xs = "a" + to_str(n);
    let r = &xs;
    let k = switch n {
        case 0 { 10 }
        default { grow(&mut xs) }
    };
    println(*r);
    return k;
}
println(to_str(pick(1)));
