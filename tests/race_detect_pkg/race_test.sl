// Intentional unsynchronized data race across two spawned tasks;
// `slangc test --race` must fail and report ThreadSanitizer: data race.
// Each goes on for a while: two short ones could run one after the other on
// the same worker, which is no race.

import "time";

gc struct Box {
    val: int,
}

fn bump(b: Box, ms: int) -> int {
    let from = time.mono();
    while (time.mono() - from) as int < ms * 1000000 {
        for i in 0..1000 { b.val = b.val + 1; }
    }
    return b.val;
}

fn test_intentional_race() {
    let b = Box { val: 0 };
    let h1 = spawn bump(b, 200);
    let h2 = spawn bump(b, 200);
    let _r1 = join_wait(h1);
    let _r2 = join_wait(h2);
    assert(b.val >= 0);
}
