// Every kind of store into shared objects that can be in a reference cycle,
// from several tasks under a mutex: a field, a field of a struct held by
// value, an opt, an enum changing variant, a list element, push and pop, a
// map insert, update, delete and growth, a store through a &mut, and values
// passing through channels and select. Each is written under the guard the
// collector of shared cycles needs (runtime/sl_rc.c), or clears its mark.
// The graph is taken apart by hand at the end, so nothing may be left under
// --mem-verify; a wrong count is a use-after-free under ASan.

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

// Large enough that a map value of it does not fit the runtime's own
// buffer for a value taken out under the guard.
struct Wide {
    a: int, b: int, c: int, d: int, e: int, f: int, g: int, h: int,
    i: int, j: int, k: int, l: int, m: int, n: int, o: int, p: int,
    at: opt[Node],
}

gc struct Node {
    id: int,
    next: opt[Node],
    pos: Pos,
    tag: Tag,
    kids: [Node],
    names: map[str]Node,
    wide: map[int]Wide,
    inbox: chan[Node],
}

gc struct World {
    mu: mutex,
    nodes: [Node],
}

fn node(id: int) -> Node {
    return Node {
        id: id, next: none, pos: Pos { label: "start", near: none },
        tag: Tag.Empty, kids: [], names: {}, wide: {}, inbox: make_chan(4),
    };
}

fn wide(n: Node) -> Wide {
    return Wide {
        a: 1, b: 2, c: 3, d: 4, e: 5, f: 6, g: 7, h: 8,
        i: 9, j: 10, k: 11, l: 12, m: 13, n: 14, o: 15, p: 16,
        at: some(n),
    };
}

fn point(slot: &mut opt[Node], n: Node) {
    *slot = some(n);
}

fn work(w: World, seed: int, rounds: int) -> int {
    let done = 0;
    for r in 0..rounds {
        mutex_lock(w.mu);
        let a = w.nodes[(seed + r) % len(w.nodes)];
        let b = w.nodes[(seed * 3 + r * 5) % len(w.nodes)];
        a.next = some(b);
        a.pos.near = some(a);
        a.pos = Pos { label: "r" + to_str(r), near: some(b) };
        point(&mut b.next, a);
        point(&mut b.pos.near, b);
        let kind = r % 4;
        if kind == 0 { a.tag = Tag.Name("n" + to_str(r)); }
        if kind == 1 { a.tag = Tag.Link(b); }
        if kind == 2 { a.tag = Tag.Many([a, b]); }
        if kind == 3 { a.tag = Tag.Empty; }
        push(a.kids, b);
        push(a.kids, a);
        a.kids[0] = b;
        if len(a.kids) > 12 {
            while len(a.kids) > 3 {
                let k = pop(a.kids);
                done += k.id - k.id;
            }
        }
        a.names["k" + to_str(r % 23)] = b;
        a.names["k" + to_str(r % 7)] = a;
        del(a.names, "k" + to_str(r % 11));
        a.wide[r % 19] = wide(b);
        a.wide[r % 5] = wide(a);
        del(a.wide, r % 13);
        chan_send(a.inbox, b);
        chan_send(a.inbox, a);
        if r % 2 == 0 {
            let got = chan_recv(a.inbox);
        } else {
            select {
                case let got = chan_recv(a.inbox) { done += 0; }
            }
        }
        let rest = chan_recv(a.inbox);
        mutex_unlock(w.mu);
        done += 1;
    }
    return done;
}

fn main_run() -> int {
    let w = World { mu: make_mutex(), nodes: [] };
    for i in 0..9 { push(w.nodes, node(i)); }
    let js: [join[int]] = [];
    for t in 0..4 { push(js, spawn work(w, t, 1500)); }
    let total = 0;
    for j in js { total += join_wait(j) ?? 0; }
    // Take the graph apart: no cycle is left for anyone to collect.
    for n in w.nodes {
        n.next = none;
        n.pos = Pos { label: "end", near: none };
        n.tag = Tag.Empty;
        while len(n.kids) > 0 { let k = pop(n.kids); }
        n.names = {};
        n.wide = {};
    }
    return total;
}

println(main_run());
