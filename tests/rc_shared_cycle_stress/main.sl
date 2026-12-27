// Shared graphs changed by several tasks while the collector of shared
// cycles looks at them (runtime/sl_scc.c). Each task links, relinks and
// moves nodes through fields, enums, lists, maps and channels, then drops
// nodes still tied to the rest, so garbage cycles form all the time beside
// live ones. A node knows its own check value: a node freed while in use
// shows as a wrong one, or as a use-after-free under ASan. Nothing may be
// left at the end.
//
//   STRESS_ROUNDS   rounds per task (default 3000)

import "proc";

enum Tag {
    Empty,
    Name(str),
    Link(Node),
    Many([Node]),
}

struct Pos {
    label: str,
    near: opt[Node],
}

gc struct Node {
    id: int,
    check: int,
    text: str,
    next: opt[Node],
    pos: Pos,
    tag: Tag,
    kids: [Node],
    names: map[str]Node,
    inbox: chan[Node],
}

gc struct World {
    mu: mutex,
    nodes: [Node],
    mail: chan[Node],
}

fn node(id: int) -> Node {
    return Node {
        id: id, check: id * 7 + 3, text: "node " + to_str(id), next: none,
        pos: Pos { label: "new", near: none }, tag: Tag.Empty, kids: [],
        names: {}, inbox: make_chan(8),
    };
}

fn bad(n: Node) -> int {
    if n.check != n.id * 7 + 3 || n.text != "node " + to_str(n.id) { return 1; }
    return 0;
}

// Follow references without the lock being let go: what they reach is live.
fn look(n: Node, depth: int) -> int {
    let wrong = bad(n);
    if depth == 0 { return wrong; }
    if let m = n.next { wrong += look(m, depth - 1); }
    if let m = n.pos.near { wrong += bad(m); }
    for k in n.kids { wrong += bad(k); }
    for name, k in n.names { wrong += bad(k); }
    return wrong;
}

fn work(w: World, seed: int, rounds: int) -> int {
    let wrong = 0;
    let s = seed * 7919 + 17;
    let held = node(seed);
    for r in 0..rounds {
        s = (s * 1103515245 + 12345) % 2147483648;
        let pick = s / 64;
        mutex_lock(w.mu);
        let n = len(w.nodes);
        let a = w.nodes[pick % n];
        let b = w.nodes[(pick / 31) % n];
        let kind = (pick / 977) % 12;
        if kind == 0 { a.next = some(b); }
        if kind == 1 { a.pos.near = some(b); b.next = some(a); }
        if kind == 2 { a.tag = Tag.Link(b); }
        if kind == 3 { a.tag = Tag.Many([a, b, held]); }
        if kind == 4 { a.tag = Tag.Name("t" + to_str(r)); }
        if kind == 5 {
            push(a.kids, b);
            push(a.kids, held);
            if len(a.kids) > 40 { a.kids = []; }
        }
        if kind == 6 && len(a.kids) > 0 { held = pop(a.kids); }
        if kind == 7 {
            a.names["k" + to_str(r % 37)] = b;
            del(a.names, "k" + to_str((r + 5) % 37));
        }
        if kind == 8 {
            select {
                case chan_send(a.inbox, b) { wrong += 0; }
                default { let old = chan_recv(a.inbox); }
            }
        }
        // a node leaves the graph, and whatever it is tied to with it
        if kind == 9 || kind == 10 { w.nodes[pick % n] = node(r); }
        if kind == 11 { held = a; }
        wrong += look(a, 2);
        mutex_unlock(w.mu);
        // outside the lock: this task's own node goes round through the mail
        select {
            case chan_send(w.mail, held) { wrong += 0; }
            default { wrong += 0; }
        }
        select {
            case let got = chan_recv(w.mail) {
                if let g = got { wrong += bad(g); }
            }
            default { wrong += 0; }
        }
        wrong += bad(held);
    }
    return wrong;
}

fn run(rounds: int) -> int {
    let w = World { mu: make_mutex(), nodes: [], mail: make_chan(16) };
    for i in 0..24 { push(w.nodes, node(i)); }
    let js: [join[int]] = [];
    for t in 0..6 { push(js, spawn work(w, t, rounds)); }
    let wrong = 0;
    for j in js { wrong += join_wait(j) ?? 1000000; }
    return wrong;
}

let rounds = to_int(proc.getenv("STRESS_ROUNDS") ?? "3000") ?? 3000;
println(run(rounds));
