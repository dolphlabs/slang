fn f(n: int) {
    let xs = "a" + to_str(n);
    let r = &xs;
    switch n {
        case 0 { println("zero"); }
        case 1 { xs = "b" + to_str(n); println(*r); }
        default { }
    }
}
f(1);
