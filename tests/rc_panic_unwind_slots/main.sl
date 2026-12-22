// A temporary held for a call takes a panic-unwind slot above the locals in
// scope, and gives it back when the call is done. It used to give back only
// its own slot: the locals registered after the block it was in still went
// above it, so the frame counted slots nothing had written for this block --
// left from an earlier one (dropped twice by a panic) or never written at
// all (a random kind: "container element kind ... is not in the program's
// element table", and the process died). zokor's request path did this on
// every handler panic. Run under --mem-verify by run_tests.sh and ASan by
// tests/sanitize.sh.

fn label(i: int) -> str {
    return "v" + to_str(i);
}

fn size(s: str) -> int {
    return len(s);
}

// Slots 0 and 1 hold a and b, the temporary is slot 2; once the block ends,
// c must be slot 0 again.
fn after_block(i: int, fail: bool) -> int {
    let total = 0;
    if i >= 0 {
        let a = label(i);
        let b = label(i + 1);
        total += len(a) + len(b) + size(label(i + 2));
    }
    let c = label(i + 3);
    if fail {
        panic("after block");
    }
    return total + len(c);
}

// The block with the temporary is skipped, so its slots are never written.
fn unwritten(i: int, fail: bool) -> int {
    let total = 0;
    if i < 0 {
        let a = label(i);
        let b = label(i + 1);
        let d = label(i + 2);
        total += len(a) + len(b) + len(d) + size(label(i + 3));
    }
    let c = label(i + 4);
    if fail {
        panic("unwritten");
    }
    return total + len(c);
}

// The same in a loop body, with a temporary inside a temporary.
fn in_loop(i: int, fail: bool) -> int {
    let total = 0;
    for k in 0..3 {
        if k == 1 {
            let a = label(i + k);
            total += len(a) + size(label(size(label(i))));
        }
        let c = label(k);
        total += len(c);
        if fail && k == 2 {
            panic("in loop");
        }
    }
    return total;
}

fn count(f: fn(int, bool) -> int, fail: bool) -> int {
    let failed = 0;
    for i in 0..500 {
        guard let _n = join_wait(spawn f(i, fail)) else {
            failed += 1;
            continue;
        }
    }
    return failed;
}

println(to_str(count(after_block, false)) + " " + to_str(count(after_block, true)));
println(to_str(count(unwritten, false)) + " " + to_str(count(unwritten, true)));
println(to_str(count(in_loop, false)) + " " + to_str(count(in_loop, true)));
