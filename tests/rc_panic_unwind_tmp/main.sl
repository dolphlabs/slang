// A panic drops the temporaries held while it happens: a value built for a
// call's argument or receiver and released once the call returns, a
// temporary map key whose lookup misses, a temporary switch scrutinee
// whose arm panics. Each was leaked when the panic skipped its release.
// Run under --mem-verify by run_tests.sh and under ASan by
// tests/sanitize.sh.

struct Box {
    name: str,
}

impl Box {
    fn grow(self: &Box, extra: str, fail: bool) -> int {
        if fail {
            panic("grow " + extra);
        }
        return len(self.name) + len(extra);
    }
}

enum Shape {
    Dot(str),
    Line(str, [int]),
}

fn label(i: int) -> str {
    return "v" + to_str(i);
}

fn boom(i: int) -> int {
    if i % 2 == 0 {
        panic("boom " + to_str(i));
    }
    return i;
}

fn two(a: str, b: str, n: int) -> int {
    return len(a) + len(b) + n;
}

fn mkbox(i: int) -> Box {
    return Box { name: label(i) };
}

fn shape(i: int) -> Shape {
    return Shape.Line(label(i), [i]);
}

fn calls(i: int) -> int {
    // nested: the outer call's temporaries are held while the inner panics
    return two(label(i), label(i + 1), two(label(i + 2), label(3), boom(i)));
}

fn methods(i: int) -> int {
    return mkbox(i).grow(label(i + 1), i % 2 == 0);
}

fn lookup(i: int) -> int {
    let m: map[str]int = {};
    m[label(1)] = 1;
    return m[label(i)];
}

fn switched(i: int) -> int {
    return switch shape(i) {
        case Shape.Dot(d) { len(d) }
        case Shape.Line(s, xs) { boom(i) + len(s) + len(xs) }
    };
}

fn run_one(which: int, i: int) -> int {
    if which == 0 {
        return calls(i);
    }
    if which == 1 {
        return methods(i);
    }
    if which == 2 {
        return lookup(i);
    }
    return switched(i);
}

let oks = 0;
let fails = 0;
for which in 0..4 {
    for i in 0..200 {
        let h = spawn run_one(which, i);
        if let v = join_wait(h) {
            oks += 1;
        } else {
            fails += 1;
        }
    }
}
println("ok " + to_str(oks) + ", failed " + to_str(fails));
