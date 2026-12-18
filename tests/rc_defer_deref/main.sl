// A deferred call's result and a store through a pointer, under RC.
//
// `defer f(&b)` with f returning a str threw the result away unreleased,
// and `*r = v` through a `&mut`, an `own` or a `gc` pointer never released
// the value it overwrote (`*r = *r + x` leaked every old string). Run under
// --mem-verify by run_tests.sh and under ASan by tests/sanitize.sh.

struct Rec {
    name: str,
    tags: [str],
}

impl Rec {
    fn title(self: &Rec) -> str {
        return "t:" + self.name;
    }
}

fn label(i: int) -> str {
    return "v" + to_str(i);
}

fn peek(r: &Rec) -> str {
    return r.name;
}

fn maybe(r: &Rec) -> opt[str] {
    if len(r.name) > 0 {
        return some(r.name + "!");
    }
    return none;
}

fn deferred() -> int {
    let r = Rec { name: label(1), tags: [label(2)] };
    defer peek(&r);
    defer r.title();
    defer maybe(&r);
    return len(r.tags);
}

fn grow(s: &mut str, n: int) {
    for i in 0..n {
        *s = *s + label(i);
    }
}

fn reset(o: &mut opt[str]) {
    *o = some(label(9));
    *o = none;
    *o = some(label(10));
}

fn replace(r: &mut Rec, i: int) {
    *r = Rec { name: label(i), tags: [label(i), label(i + 1)] };
}

fn through_refs() -> int {
    let s = label(0);
    grow(&mut s, 5);
    let o: opt[str] = none;
    reset(&mut o);
    let r = Rec { name: label(3), tags: [] };
    replace(&mut r, 4);
    let keep = label(5);
    let t = label(6);
    let tr = &mut t;
    *tr = keep;
    return len(s) + len(o ?? "") + len(r.tags) + len(t) + len(keep);
}

fn make_box(i: int) -> gc Rec {
    let g: gc Rec = Rec { name: label(i), tags: [] };
    return g;
}

fn through_boxes() -> int {
    let g = make_box(1);
    let alias = g;
    *g = Rec { name: label(20), tags: [label(21)] };
    let local: gc Rec = Rec { name: label(30), tags: [] };
    *local = Rec { name: label(31), tags: [label(32)] };
    let b: own Rec = Rec { name: label(40), tags: [] };
    *b = Rec { name: label(41), tags: [] };
    return len(alias.name) + len(alias.tags) + len(local.tags) + len(b.name);
}

println(deferred());
println(through_refs());
println(through_boxes());
