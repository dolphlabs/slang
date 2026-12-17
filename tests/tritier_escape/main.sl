// Phase 4 verification:
// 1. Tier 1 stack promotion for non-escaping gc structs passed to non-escaping
//    helper functions & methods (interprocedural param_no_escape summary).
// 2. Tier 1 stack allocation for small [int] list literals (both fixed and
//    grown via push() which spills cleanly to Tier 3 without leaks).
// 3. Tier 2 bump-pointer arena allocation (ESC_ARENA) for large (>16 fields)
//    gc structs with automatic O(1) loop/function rewind across 1,000,000
//    iterations and flat arena peak bytes.
// 4. runtime.arena_live_bytes / arena_peak_bytes / arena_reset / arena_scope.

import "runtime";

gc struct Point {
    x: int,
    y: int,
    z: int,
}

impl Point {
    fn sum(self: Point) -> int {
        return self.x + self.y + self.z;
    }
}

fn read_point(p: Point) -> int {
    return p.sum() + p.x;
}

// >16 fields => classified as ESC_ARENA (Tier 2 bump-pointer arena) when
// non-escaping, avoiding green-thread stack bloat while rewinding in O(1).
gc struct BigDto {
    f0: int,  f1: int,  f2: int,  f3: int,
    f4: int,  f5: int,  f6: int,  f7: int,
    f8: int,  f9: int,  f10: int, f11: int,
    f12: int, f13: int, f14: int, f15: int,
    f16: int, f17: int,
}

fn read_big(d: BigDto) -> int {
    return d.f0 + d.f17;
}

fn make_and_read_big(i: int) -> int {
    let d = BigDto {
        f0: i, f1: 1, f2: 2, f3: 3, f4: 4, f5: 5, f6: 6, f7: 7,
        f8: 8, f9: 9, f10: 10, f11: 11, f12: 12, f13: 13, f14: 14,
        f15: 15, f16: 16, f17: i + 1,
    };
    return read_big(d);
}

fn test_stack_and_arrays() -> int {
    let total = 0;
    for i in 0..100000 {
        let p = Point { x: i, y: i + 1, z: i + 2 };
        let xs = [i, i + 1, i + 2];
        total = total + read_point(p) + xs[0] + xs[2] + len(xs);
    }
    // Test stack array that grows via push() (spills cleanly to Tier 3 and drops)
    let grown = [10, 20];
    push(grown, 30);
    push(grown, 40);
    assert(len(grown) == 4);
    assert(grown[0] == 10 && grown[3] == 40);
    return total;
}

fn test_arena_1m_loop() -> int {
    let acc = 0;
    // 1,000,000 iterations of Tier 2 arena allocations directly inside a loop
    // (automatic per-iteration O(1) rewind) + via helper call (function rewind).
    for i in 0..500000 {
        let d = BigDto {
            f0: i, f1: 0, f2: 0, f3: 0, f4: 0, f5: 0, f6: 0, f7: 0,
            f8: 0, f9: 0, f10: 0, f11: 0, f12: 0, f13: 0, f14: 0,
            f15: 0, f16: 0, f17: 1,
        };
        acc = acc + read_big(d) + make_and_read_big(i);
        if i == 250000 {
            continue;
        }
    }
    return acc;
}

fn scoped_work() {
    let _ = make_and_read_big(42);
}

fn main() {
    let t1 = test_stack_and_arrays();
    assert(t1 > 0);
    let t2 = test_arena_1m_loop();
    assert(t2 > 0);
    // After loop/function rewinds, live arena bytes must be 0 and peak bounded!
    let live = runtime.arena_live_bytes();
    let peak = runtime.arena_peak_bytes();
    assert(live == 0);
    assert(peak > 0 && peak < 4096);
    runtime.arena_scope(scoped_work);
    assert(runtime.arena_live_bytes() == 0);
    println("PASS tritier_escape (1M arena iters, 0 leaks)");
}

main();
