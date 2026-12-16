// End-to-end test for Slang Scope-Owned (Tri-Tier) deterministic RC memory.
// Verified with: slangc tests/tritier_rc/main.sl --mem=tritier --mem-verify --run

gc struct Box {
    val: int
}

gc struct Pair {
    left: Box,
    right: Box
}

fn make_box(v: int) -> Box {
    let b = Box { val: v };
    return b; // auto-move: 0 retain, 0 release
}

fn read_box(b: Box) -> int {
    // Borrowed parameter: 0 retain, 0 release
    return b.val;
}

fn early_exit(flag: bool) -> int {
    let a = make_box(10);
    let b = make_box(20);
    if flag {
        return read_box(a); // must deterministically release both a and b!
    }
    return read_box(a) + read_box(b);
}

fn main() {
    // 1. Basic alloc, alias, borrow, and drop
    let a = make_box(42);
    let b = a;
    assert(read_box(a) == 42);
    assert(read_box(b) == 42);

    // 2. Self-assignment and reassignment
    a = a;
    assert(a.val == 42);
    a = make_box(100);
    assert(a.val == 100);
    assert(b.val == 42);

    // 3. Nested gc struct fields + field mutation
    let p = Pair { left: a, right: b };
    assert(p.left.val == 100);
    assert(p.right.val == 42);
    p.left = make_box(200);
    assert(p.left.val == 200);
    assert(a.val == 100);

    // 4. Early return cleanup
    assert(early_exit(true) == 10);
    assert(early_exit(false) == 30);

    // 5. Loop churn (10,000 iterations, must free every single one with 0 leaks)
    let sum = 0;
    for i in 0..10000 {
        let tmp = Box { val: i };
        sum = sum + tmp.val;
    }
    assert(sum == 49995000);

    println("PASS tritier_rc");
}

main();
