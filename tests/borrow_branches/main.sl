// What stays allowed at a select or a switch: a borrow that is over, a
// borrow used in one arm while another arm replaces the value, and a loop
// that borrows again each time round.

fn over(n: int) {
    let xs = "a" + to_str(n);
    let r = &xs;
    println(*r);
    let c: chan[int] = make_chan(1);
    chan_send(c, n);
    select {
        case let v = chan_recv(c) { xs = "b" + to_str(n); }
        default { }
    }
    println(xs);
    switch n {
        case 0 { println("zero"); }
        case 1 { xs = "c" + to_str(n); }
        default { xs = "d"; }
    }
    println(xs);
}

fn other_arm(n: int) {
    let xs = "a" + to_str(n);
    let r = &xs;
    let c: chan[int] = make_chan(1);
    select {
        case let v = chan_recv(c) { println(*r); }
        default { xs = "b" + to_str(n); println(xs); }
    }
    let q = &xs;
    switch n {
        case 0 { println(*q); }
        case 1 { xs = "c" + to_str(n); println(xs); }
        default { println(*q); }
    }
}

fn again(n: int) {
    let xs = "a";
    let c: chan[int] = make_chan(n);
    let i = 0;
    while i < n {
        let r = &xs;
        let size = len(*r);
        select {
            case chan_send(c, size) { xs = xs + "x"; }
            default { break; }
        }
        i = i + 1;
    }
    println(xs);
}

over(1);
other_arm(1);
again(3);
