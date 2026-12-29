// A list lets go of what it holds through the same call as a string, since a
// slot may hold a literal. An object let go that way must still drop its own
// fields and leave the cycle collector's buffer, not go straight back to the
// allocator as a string's block does.
gc struct Node {
    name: str,
    kids: [Node],
}

fn tree(depth: int, n: int) -> Node {
    let kids: [Node] = [];
    if depth > 0 {
        push(kids, tree(depth - 1, n));
        push(kids, tree(depth - 1, n + 1));
    }
    return Node { name: "node " + to_str(n), kids: kids };
}

fn size(t: Node) -> int {
    let sum = len(t.name);
    for k in t.kids { sum = sum + size(k); }
    return sum;
}

fn round(i: int) -> int {
    let t = tree(4, i);
    // a second owner that goes first: the node waits in the collector's
    // buffer when the list drops it
    let first = t.kids[0];
    let seen = len(first.name);
    return size(t) + seen;
}

let i = 0;
let sum = 0;
while i < 2000 {
    sum = sum + round(i % 10);
    i = i + 1;
}
println(to_str(sum));
