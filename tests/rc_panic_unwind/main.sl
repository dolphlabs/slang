// A panic in a spawned task, or inside a joined spawn run in place (a
// protected call), drops what the frames it leaves own: every owned local
// of every slang frame between the panic and the task's start or the
// protected call. It used to abandon them, and each panic leaked them.
// Each function below runs once returning normally and once panicking,
// many times over, so both the unlinking on return and the dropping on a
// panic are exercised. Run under --mem-verify by run_tests.sh (no block may
// be left), under ASan by tests/sanitize.sh and TSan by tests/race.sh.

struct Rec {
    name: str,
    tags: [str],
}

gc struct Node {
    id: int,
    label: str,
}

enum Shape {
    Dot(str),
    Line(str, [int]),
}

fn label(i: int) -> str {
    return "v" + to_str(i);
}

fn maybe(i: int) -> opt[str] {
    if i % 2 == 0 {
        return some(label(i));
    }
    return none;
}

fn checked(i: int) -> result[str, str] {
    if i >= 0 {
        return ok(label(i));
    }
    return err(label(-i));
}

// every kind of owned local, then a panic (or not) in the innermost scope
fn locals(i: int, fail: bool) -> int {
    let s = label(i);
    let xs = [label(i), label(i + 1)];
    let m: map[str]int = {};
    m[label(i)] = i;
    let o = maybe(i);
    let r = checked(i);
    let rec = Rec { name: label(i), tags: [label(i)] };
    let n = Node { id: i, label: label(i) };
    let local_node = Node { id: i + 1, label: label(i + 1) };
    let boxed: gc Rec = Rec { name: label(i + 2), tags: [] };
    let grown = [i];
    for k in 0..20 {
        push(grown, k);
    }
    let total = len(s) + len(xs) + len(m) + len(rec.tags) + n.id + len(boxed.name);
    total += local_node.id + len(grown);
    if let v = o {
        total += len(v);
    }
    guard let rv = r else { return -1; }
    for t in [label(i), label(i + 3)] {
        let inner = t + "!";
        total += len(inner);
        if fail && i % 5 == 0 {
            panic("locals " + to_str(i));
        }
    }
    let sh = Shape.Line(label(i), [i, i]);
    switch sh {
    case Shape.Dot(d) { total += len(d); }
    case Shape.Line(a, ys) {
        total += len(a) + len(ys);
        if fail {
            panic("switch " + rv);
        }
    }
    }
    return total;
}

// three frames that own something, the innermost one panicking
fn level3(i: int, fail: bool) -> int {
    let c = label(i * 3);
    return locals(i, fail) + len(c);
}

fn level2(i: int, fail: bool) -> int {
    let b = [label(i * 2)];
    let got = level3(i, fail);
    return got + len(b);
}

fn level1(acc: str, i: int, fail: bool) -> int {
    acc = acc + label(i); // a reassigned parameter: owned from here on
    let a = label(i);
    return level2(i, fail) + len(a) + len(acc);
}

// a deep stack (grown while the call runs), then a panic at the bottom
fn deep(n: int, fail: bool) -> int {
    let mine = label(n);
    let pad = [n];
    push(pad, n + 1);
    if n == 0 {
        if fail {
            panic("deep end");
        }
        return len(mine);
    }
    return deep(n - 1, fail) + pad[1] - pad[0];
}

fn worker(i: int, fail: bool, out: chan[int]) {
    let held = label(i);
    let r = level1("start", i, fail);
    chan_send(out, r + len(held));
}

fn run() -> str {
    let fails = 0;
    let oks = 0;
    // protected calls: the panic comes back to join_wait
    for i in 0..400 {
        let h = spawn level1("p", i, i % 3 == 0);
        if let v = join_wait(h) {
            oks += 1;
        } else {
            fails += 1;
        }
    }
    let hd = spawn deep(3000, true);
    let deep_failed = (join_wait(hd) ?? -1) < 0;
    let hd2 = spawn deep(3000, false);
    let deep_ok = join_wait(hd2) ?? -1;
    // tasks of their own: a panic ends the task, its frames dropped
    let out: chan[int] = make_chan(400);
    for i in 0..200 {
        spawn worker(i, i % 4 == 0, out);
    }
    let got = 0;
    for i in 0..150 {
        let v = chan_recv(out) ?? -1;
        if v >= 0 {
            got += 1;
        }
    }
    return "ok " + to_str(oks) + ", failed " + to_str(fails) + ", deep failed " +
           to_str(deep_failed) + ", deep " + to_str(deep_ok) + ", workers " + to_str(got);
}

println(run());
