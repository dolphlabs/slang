// What the first send of a large value to another task costs. The first
// send marks everything the value reaches as shared (sl_mark_shared_deep,
// runtime/sl_rc.c); a second send of the same value finds it marked.
//
//   slangc bench/share/main.sl -o /tmp/share && /tmp/share [objects]
//
// One line for each shape: ns to build, and to send first and again, per
// object, and the first send in all.

import "proc";
import "time";

gc struct Item { id: int, name: str }
gc struct Tree { left: opt[Tree], right: opt[Tree] }
gc struct Peer { v: int, prev: opt[Peer], next: opt[Peer] }

fn tree(depth: int) -> Tree {
    if depth == 0 { return Tree { left: none, right: none }; }
    return Tree { left: some(tree(depth - 1)), right: some(tree(depth - 1)) };
}

fn us(t: duration) -> str { return to_str((t as int) / 1000) + " us"; }

fn send[T](what: str, n: int, built: duration, v: T) {
    let ch: chan[T] = make_chan(2);
    let t0 = time.mono();
    chan_send(ch, v);
    let first = time.mono() - t0;
    t0 = time.mono();
    chan_send(ch, v);
    let again = time.mono() - t0;
    println(what + ": n " + to_str(n) + ", build " + to_str((built as int) / n) +
            " ns each, first send " + to_str((first as int) / n) + " ns each, " +
            us(first) + " in all, again " + to_str(again as int) + " ns");
}

fn all(n: int) {
    let t = time.mono();
    let ints: [int] = [];
    for i in 0..n { push(ints, i); }
    send("[int]", n, time.mono() - t, ints);

    t = time.mono();
    let strs: [str] = [];
    for i in 0..n { push(strs, "item " + to_str(i)); }
    send("[str]", n, time.mono() - t, strs);

    t = time.mono();
    let items: [Item] = [];
    for i in 0..n { push(items, Item { id: i, name: "x" }); }
    send("[Item]", n, time.mono() - t, items);

    t = time.mono();
    let named: map[str]Item = {};
    for i in 0..n { named["k" + to_str(i)] = Item { id: i, name: "x" }; }
    send("map[str]Item", n, time.mono() - t, named);

    let depth = 0;
    let size = 1;
    while size * 2 < n { size = size * 2; depth += 1; }
    t = time.mono();
    let root = tree(depth);
    send("tree", size * 2 - 1, time.mono() - t, root);

    // linked both ways: every object can be in a cycle
    t = time.mono();
    let peers: [Peer] = [];
    for i in 0..n { push(peers, Peer { v: i, prev: none, next: none }); }
    for i in 1..n {
        peers[i].prev = some(peers[i - 1]);
        peers[i - 1].next = some(peers[i]);
    }
    send("peers", n, time.mono() - t, peers);
}

let args = proc.args();
let n = 1000000;
if len(args) > 1 { n = to_int(args[1]) ?? n; }
all(n);
