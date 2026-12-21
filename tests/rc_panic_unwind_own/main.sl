// A panic drops the `own` locals (and arenas) of the frames it leaves,
// through the same drop a scope's end does, and not one that was moved
// away first: a moved box is freed by whoever took it, never twice. Each
// function runs returning normally and panicking, many times over. Run
// under --mem-verify by run_tests.sh (no RC block left), ASan by
// tests/sanitize.sh (no double free, no use of a dropped box).

struct Rec {
    name: str,
    tags: [str],
}

fn label(i: int) -> str {
    return "v" + to_str(i);
}

fn take(r: own Rec) -> int {
    return len(r.name) + len(r.tags);
}

fn boxes(i: int, fail: bool) -> int {
    let a: own Rec = Rec { name: label(i), tags: [label(i)] };
    let moved: own Rec = Rec { name: label(i + 1), tags: [] };
    let total = take(moved);
    let maybe: own Rec = Rec { name: label(i + 2), tags: [label(i + 3)] };
    if i % 2 == 0 {
        total += take(maybe);
    }
    let re: own Rec = Rec { name: label(i + 4), tags: [] };
    total += take(re);
    re = Rec { name: label(i + 5), tags: [label(i + 6)] };
    let ar = arena_new(256);
    let w = ar.wire(16);
    total += len(w);
    if fail && i % 3 == 0 {
        panic("boxes " + to_str(i));
    }
    return total + len(a.name) + len(re.tags);
}

fn param_owner(r: own Rec, fail: bool) -> int {
    let inner = label(len(r.name));
    if fail {
        panic("param " + inner);
    }
    return take(r) + len(inner);
}

fn run() -> str {
    let oks = 0;
    let fails = 0;
    for i in 0..300 {
        let h = spawn boxes(i, true);
        if let v = join_wait(h) {
            oks += 1;
        } else {
            fails += 1;
        }
        let h2 = spawn param_owner(Rec { name: label(i), tags: [label(i)] }, i % 4 == 0);
        if let v = join_wait(h2) {
            oks += 1;
        } else {
            fails += 1;
        }
    }
    return "ok " + to_str(oks) + ", failed " + to_str(fails);
}

println(run());
