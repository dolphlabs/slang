fn f(n: int) {
    let xs = "a" + to_str(n);
    let r = &xs;
    switch n {
        case 0 { return; }
        case 1 { println("one"); }
        default { }
    }
    xs = "b" + to_str(n);
    println(*r);
}
f(1);
