// The cycle collector on a long, live, cyclic structure: a doubly linked
// list of 300,000 nodes, the shape of an LRU cache. Each prev/next link
// makes the node type cyclic, so every release of a node that stays alive
// buffers it as a possible cycle root, and each collection walks
// everything those roots reach -- the whole list.
//
// Two bugs this pins. The walk recursed once per node, so a collection
// over this list went 300,000 C frames deep (a SIGBUS before stacks grew
// on a guard-page fault). And the collection ran every 256 buffered roots
// however little it freed, rescanning the whole list each time: this
// program took 37 s. The walk now keeps its own stack, and an
// unproductive collection raises the trigger: about 0.5 s, 0.8 s under
// ASan. The 15 s bound below fails the old behaviour with a wide margin
// for slow hosts.
//
// Garbage cycles made after the list exists must still be found: the
// last part drops 1,000 two-node cycles and checks, under --mem-verify
// in the leak sweep, that nothing is left.
import "time";

gc struct Node {
    v: int,
    prev: opt[Node],
    next: opt[Node],
}

fn build(n: int) -> Node {
    let head = Node { v: 0, prev: none, next: none };
    let tail = head;
    for i in 1..n {
        let x = Node { v: i, prev: some(tail), next: none };
        tail.next = some(x);
        tail = x;
    }
    return head;
}

fn sum(head: Node) -> int {
    let s = 0;
    let cur: opt[Node] = some(head);
    while true {
        guard let c = cur else { break; }
        s += c.v;
        cur = c.next;
    }
    return s;
}

fn churn(head: Node, rounds: int) -> int {
    // Each step takes and drops a reference to a live node: a possible
    // root every time, none of them garbage.
    let touched = 0;
    for r in 0..rounds {
        let cur: opt[Node] = some(head);
        let k = 0;
        while k < 1000 {
            guard let c = cur else { break; }
            touched += 1;
            cur = c.next;
            k += 1;
        }
    }
    return touched;
}

fn garbage_cycles(n: int) -> int {
    let made = 0;
    for i in 0..n {
        let a = Node { v: i, prev: none, next: none };
        let b = Node { v: i, prev: some(a), next: none };
        a.next = some(b);
        made += 1;
    }
    return made;
}

let t0 = time.mono();
let head = build(300000);
println(sum(head));
println(churn(head, 2000));
let secs = ((time.mono() - t0) as int) / 1000000000;
assert(secs < 15, "building and churning the list took " + to_str(secs) + " s");
println(garbage_cycles(1000));
println(sum(head));
