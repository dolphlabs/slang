// `gc T` boxes are reference counted: an RC block of T's type id whose
// table row drops T's fields, or, when the box does not escape, a stack
// slot whose fields are dropped at scope exit. Both used to leak the box
// and everything in it. Run under --mem-verify by run_tests.sh and under
// ASan by tests/sanitize.sh.

struct Rec {
    name: str,
    items: [int],
}

struct Holder {
    r: gc Rec,
    tag: str,
}

fn label(i: int) -> str {
    return "r" + to_str(i);
}

// does not escape: a stack box
fn local_box(i: int) -> int {
    let g: gc Rec = Rec { name: label(i), items: [i, i + 1] };
    g.items = [1, 2, 3];
    g.name = label(i + 1);
    return len(g.items) + len(g.name);
}

// escapes by return: a heap box
fn make(i: int) -> gc Rec {
    let g: gc Rec = Rec { name: label(i), items: [i] };
    return g;
}

// read through a borrowed box
fn total(g: gc Rec) -> int {
    let n = 0;
    for x in g.items {
        n += x;
    }
    return n;
}

fn aliases() -> int {
    let a = make(1);
    let b = a;
    b.name = label(100);
    let n = len(a.name);
    a = make(2);
    return n + len(a.name) + len(b.name) + total(b);
}

fn in_containers() -> int {
    let xs: [gc Rec] = [];
    for i in 0..20 {
        push(xs, make(i));
    }
    let m: map[str]gc Rec = {};
    m["a"] = xs[3];
    m["b"] = make(50);
    m["a"] = make(51);
    let h = Holder { r: xs[0], tag: label(7) };
    h.r = xs[1];
    let n = 0;
    for g in xs {
        n += total(g);
    }
    return n + len(m["a"].name) + len(h.r.name);
}

fn copied_out() -> str {
    let g: gc Rec = Rec { name: label(9), items: [] };
    let r: Rec = *g;
    return r.name;
}

fn consume(c: chan[gc Rec]) -> int {
    let r = chan_recv(c) ?? make(0);
    return total(r) + len(r.name);
}

// sent to another task: shared counts
fn shared() -> int {
    let g = make(5);
    let c: chan[gc Rec] = make_chan(4);
    let j = spawn consume(c);
    chan_send(c, g);
    return join_wait(j) ?? -1;
}

println(local_box(3));
println(aliases());
println(in_containers());
println(copied_out());
println(shared());
