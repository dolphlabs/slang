// What may still be given to a task beside the fail_spawn_ref* tests: values
// copied out of a reference, objects that hold themselves, functions that
// take references, and an arena, which moves.
struct P { x: int, name: str }
gc struct Node { v: int, next: opt[Node], kids: [Node] }

fn copied(p: P, n: int) -> str { return p.name + to_str(p.x + n); }

fn from_ref(p: &P, n: &int) -> join[str] {
    return spawn copied(*p, *n);
}

fn total(n: Node) -> int {
    let t = n.v;
    if let k = n.next { t = t + total(k); }
    for k in n.kids { t = t + total(k); }
    return t;
}

fn deref(p: &int) -> int { return *p * 2; }

fn apply(f: fn(&int) -> int, n: int) -> int { return f(&n); }

fn fill(a: arena, n: int) -> int {
    let r = a.alloc(n);
    return *r + 1;
}

fn start() -> join[int] {
    let a = arena_new(64);
    return spawn fill(a, 4);
}

let p = P { x: 1, name: "p" };
let n = 2;
println(join_wait(from_ref(&p, &n)) ?? "?");

let leaf = Node { v: 3, next: none, kids: [] };
let c: chan[Node] = make_chan(1);
chan_send(c, Node { v: 1, next: some(leaf), kids: [leaf, leaf] });
if let got = chan_recv(c) { println(join_wait(spawn total(got)) ?? -1); }

println(join_wait(spawn apply(deref, 21)) ?? -1);
println(join_wait(start()) ?? -1);
