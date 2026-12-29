fn f(n: int) {
    let xs = "a" + to_str(n);
    let r = &xs;
    let c: chan[int] = make_chan(1);
    chan_send(c, n);
    select {
        case let v = chan_recv(c) {
            xs = "b" + to_str(n);
            println(*r);
        }
        default { }
    }
}
f(1);
