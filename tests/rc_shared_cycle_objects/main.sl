// Reference cycles among objects another task has seen: a pair, a parent
// and its list of children, a map, and a list holding itself through an
// enum. The per-task collector skips shared objects, so each one leaks
// until the shared collector exists (shared-cycles-design.md).

gc struct Pair {
    v: int,
    other: opt[Pair],
}

gc struct Node {
    v: int,
    up: opt[Node],
    kids: [Node],
}

gc struct Dir {
    v: int,
    up: opt[Dir],
    names: map[str]Dir,
}

enum Json {
    Num(int),
    List([Json]),
}

fn see_pair(p: Pair) -> int { return p.v; }
fn see_node(n: Node) -> int { return len(n.kids); }
fn see_dir(d: Dir) -> int { return len(d.names); }
fn see_list(l: [Json]) -> int { return len(l); }

fn pair(i: int) -> int {
    let a = Pair { v: i, other: none };
    let b = Pair { v: i, other: some(a) };
    a.other = some(b);
    let h = spawn see_pair(a);
    return join_wait(h) ?? 0;
}

fn tree() -> int {
    let root = Node { v: 0, up: none, kids: [] };
    for i in 0..3 {
        push(root.kids, Node { v: i, up: some(root), kids: [] });
    }
    let h = spawn see_node(root);
    return join_wait(h) ?? 0;
}

fn dirs() -> int {
    let root = Dir { v: 0, up: none, names: {} };
    root.names["a"] = Dir { v: 1, up: some(root), names: {} };
    root.names["b"] = Dir { v: 2, up: some(root), names: {} };
    let h = spawn see_dir(root);
    return join_wait(h) ?? 0;
}

fn selfish(i: int) -> int {
    let l: [Json] = [Json.Num(i)];
    push(l, Json.List(l));
    let h = spawn see_list(l);
    return join_wait(h) ?? 0;
}

// Linked only after the other task has it.
fn late(i: int) -> int {
    let a = Pair { v: i, other: none };
    let h = spawn see_pair(a);
    let n = join_wait(h) ?? 0;
    a.other = some(Pair { v: i, other: some(a) });
    return n;
}

let pairs = 0;
let kids = 0;
let names = 0;
let items = 0;
for i in 0..500 {
    pairs += pair(i) + late(i);
    kids += tree();
    names += dirs();
    items += selfish(i);
}
println(pairs);
println(kids);
println(names);
println(items);
