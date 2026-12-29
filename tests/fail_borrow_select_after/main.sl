fn f(n: int) {
    let xs = "a" + to_str(n);
    let r = &xs;
    let c: chan[int] = make_chan(1);
    select {
        case let v = chan_recv(c) { println("got one"); }
        default { }
    }
    xs = "b" + to_str(n);
    println(*r);
}
f(1);
