// Garbage cycles freed by the cycle collector (ORC) while a list of their
// members is being dropped. A member's drop releasing another member of
// the same dead cycle took its count from 0 to UINT32_MAX, which registered
// it as a possible root of the next collection; this collection then freed
// it, and the next one read freed memory. Run under ASan by
// tests/sanitize.sh and under --mem-verify by run_tests.sh.

gc struct Node {
    id: int,
    name: str,
    next: opt[Node],
    kids: [Node],
}

fn ring(n: int, base: int) -> [Node] {
    let xs: [Node] = [];
    for i in 0..n {
        let none_node: opt[Node] = none;
        push(xs, Node { id: base + i, name: "n" + to_str(base + i), next: none_node, kids: [] });
    }
    for i in 0..n {
        xs[i].next = some(xs[(i + 1) % n]);
        push(xs[i].kids, xs[(i + n - 1) % n]);
    }
    return xs;
}

fn churn(rounds: int) -> int {
    let total = 0;
    for r in 0..rounds {
        let xs = ring(40, r * 100);
        total += len(xs) + len(xs[0].name);
    }
    return total;
}

println(churn(300));
