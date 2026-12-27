// Cycles whose objects hold an empty bytes. `b""` is one static value with
// no header of its own, and both cycle collectors, which follow every
// reference in an object, read the header it does not have: whatever global
// lay before it decided what became of it. ASan reports the read
// (tests/sanitize.sh).

gc struct Node {
    id: int,
    data: bytes,
    next: opt[Node],
}

fn pair(i: int) -> int {
    let a = Node { id: i, data: b"", next: none };
    let b = Node { id: 1, data: b"", next: some(a) };
    a.next = some(b);
    return b.id + len(a.data);
}

fn see(n: Node) -> int { return n.id + len(n.data); }

fn shared_pair(i: int) -> int {
    let a = Node { id: i, data: b"", next: none };
    let b = Node { id: 1, data: b"", next: some(a) };
    a.next = some(b);
    let h = spawn see(b);
    return join_wait(h) ?? 0;
}

let n = 0;
for i in 0..2000 { n += pair(i); }
for i in 0..200 { n += shared_pair(i); }
println(n);
