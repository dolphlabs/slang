// A cyclic object that is a possible cycle root (in its task's ORC buffer)
// and is then sent to another task. Sharing it takes it out of the buffer
// (sl_mark_shared_deep, sl_orc_forget_root): a buffer holds only what its
// own task alone touches, and a collection over a shared object would race
// the other task's atomic counts. The sender keeps making roots so its
// collections run while the receiver uses and drops what it was sent. Run
// under --mem-verify by run_tests.sh, ASan by tests/sanitize.sh and TSan by
// tests/race.sh.

gc struct Node {
    id: int,
    name: str,
    next: opt[Node],
}

fn make(i: int) -> Node {
    let none_node: opt[Node] = none;
    return Node { id: i, name: "n" + to_str(i), next: none_node };
}

fn consume(c: chan[Node], out: chan[int]) {
    let total = 0;
    while true {
        guard let n = chan_recv(c) else { break; }
        n.next = some(make(n.id + 1));
        if let m = n.next {
            total += m.id - n.id;
        }
        total += len(n.name) - len(n.name);
    }
    chan_send(out, total);
}

let c: chan[Node] = make_chan(16);
let out: chan[int] = make_chan(1);
spawn consume(c, out);
for i in 0..3000 {
    let a = make(i);
    let b = a;
    b = make(-i);
    // a's count went 2 -> 1: a possible root, in this task's buffer
    let r1 = make(i * 2);
    let r2 = r1;
    r2 = make(0);
    chan_send(c, a);
}
chan_close(c);
println(chan_recv(out) ?? -1);
