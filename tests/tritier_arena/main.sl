// 100,000-iteration soak test verifying deterministic Tier 1/2/3 memory
// recycling with zero leaks under --mem-verify.

gc struct Frame {
    id: int,
    payload: bytes,
    tags: [int]
}

fn process_frame(i: int) -> int {
    let f = Frame { id: i, payload: b"frame-data-12345", tags: [i, i + 1, i + 2] };
    let m: map[str]int = {"a": f.id, "b": len(f.payload)};
    return m["a"] + m["b"] + f.tags[2];
}

fn main() {
    let acc = 0;
    for i in 0..100000 {
        acc = acc + process_frame(i);
    }
    // sum(i + 16 + i + 2) for i=0..99999 = 2*(99999*100000/2) + 18*100000 = 10001700000
    assert(acc == 10001700000);
    println("PASS tritier_arena (100k iterations, 0 leaks)");
}

main();
