// End-to-end test for deterministic Tier 3 RC on arrays, maps, and bytes.
// Verified with: slangc tests/tritier_containers/main.sl --mem=tritier --mem-verify --run

gc struct Bucket {
    nums: [int],
    counts: map[str]int,
    raw: bytes
}

fn make_nums(n: int) -> [int] {
    let xs: [int] = [];
    for i in 0..n {
        push(xs, i * 2);
    }
    return xs; // auto-move: 0 retain, 0 release
}

fn sum_nums(xs: [int]) -> int {
    // Borrowed parameter: 0 retain, 0 release
    let s = 0;
    for i in 0..len(xs) {
        s = s + xs[i];
    }
    return s;
}

fn main() {
    // 1. Array growth, alias, borrow, auto-move return, and deterministic drop
    let a = make_nums(100);
    let b = a;
    assert(sum_nums(a) == 9900);
    assert(sum_nums(b) == 9900);

    // 2. Map growth (triggers sl_map_grow + immediate old-buffer free)
    let m: map[str]int = {};
    m["a"] = 1;
    m["b"] = 2;
    m["c"] = 3;
    m["d"] = 4;
    m["e"] = 5;
    m["f"] = 6;
    m["g"] = 7;
    m["h"] = 8;
    m["i"] = 9;
    m["j"] = 10;
    assert(m["j"] == 10);

    // 3. Bytes literal, empty b"", and slicing
    let empty = b"";
    assert(len(empty) == 0);
    let data = b"hello world";
    let sub = data[0..5];
    assert(len(sub) == 5);

    // 4. gc struct owning array, map, and bytes fields
    let bk = Bucket { nums: a, counts: m, raw: sub };
    assert(len(bk.nums) == 100);
    assert(bk.counts["a"] == 1);
    assert(len(bk.raw) == 5);

    // 5. Loop churn (1,000 iterations creating & dropping arrays, maps, bytes: 0 leaks!)
    let total = 0;
    for i in 0..1000 {
        let tmp: [int] = [];
        push(tmp, i);
        push(tmp, i + 1);
        let tm: map[str]int = {};
        tm["k"] = i;
        let tb = b"abc";
        total = total + tmp[0] + tm["k"] + len(tb);
    }
    assert(total == 1002000);

    println("PASS tritier_containers");
}

main();
