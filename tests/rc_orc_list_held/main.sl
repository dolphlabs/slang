// A garbage cycle whose last outside reference was to a list or a map in
// it, not to a struct. Only structs registered with the cycle collector
// when released, so letting go of the container told nobody: the cycle
// leaked if a collection had already run while the container was held, and
// always when no struct was in it (a list holding itself through an enum).
// Run under --mem-verify by run_tests.sh and under ASan by sanitize.sh.

gc struct Node {
    v: int,
    up: opt[Node],
    kids: [Node],
}

gc struct Dir {
    up: opt[Dir],
    names: map[str]Dir,
}

// The same through a value struct's slot in the list.
struct Link {
    to: Hub,
    w: int,
}

gc struct Hub {
    links: [Link],
}

enum Json {
    Num(int),
    List([Json]),
}

// slangc crashed on a struct holding an enum that holds itself.
gc struct Doc {
    root: Json,
    id: int,
}

fn kids() -> [Node] {
    let a = Node { v: 1, up: none, kids: [] };
    let b = Node { v: 2, up: some(a), kids: [] };
    push(a.kids, b);
    return a.kids;
}

fn names() -> map[str]Dir {
    let a = Dir { up: none, names: {} };
    let b = Dir { up: some(a), names: {} };
    a.names["b"] = b;
    return a.names;
}

fn links() -> [Link] {
    let a = Hub { links: [] };
    push(a.links, Link { to: a, w: 1 });
    return a.links;
}

fn selfish(i: int) -> int {
    let l: [Json] = [Json.Num(i)];
    push(l, Json.List(l));
    return len(l);
}

// Enough garbage that collections run while the caller holds its cycle.
fn churn() -> int {
    let n = 0;
    for i in 0..600 {
        let k = kids();
        n += k[0].v;
    }
    return n;
}

fn held() -> int {
    let k = kids();
    let m = names();
    let l = links();
    let n = churn();
    return n + k[0].v + len(m) + l[0].w;
}

let total = 0;
for i in 0..20 {
    total += held();
}
println(total);

let sum = 0;
for i in 0..1000 {
    sum += selfish(i);
}
println(sum);

let d = Doc { root: Json.List([Json.Num(3)]), id: 7 };
println(d.id);
