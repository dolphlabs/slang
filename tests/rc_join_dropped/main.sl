// A join handle dropped while its task is still running. The task holds
// a reference of its own to the join until it has finished it (taken at
// the spawn site, released by the spawn trampoline), so the join is never
// freed under a task about to store its result. Run under ASan by
// tests/sanitize.sh. Not under --mem-verify: tasks still running when
// main returns hold their joins at exit.

fn name(i: int) -> str {
    return "n" + to_str(i);
}

fn greet(i: int) -> str {
    return "hello " + name(i);
}

// A join dropped before its task finishes: the task holds its own
// reference until it is done.
fn early() -> int {
    for i in 0..20 {
        let j = spawn greet(i);
    }
    let last = spawn greet(1);
    guard let s = join_wait(last) else { return -1; }
    return len(s);
}

println(early());
