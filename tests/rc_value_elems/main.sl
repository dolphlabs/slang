// Lists and maps whose elements are RC values -- opt[T], result[T, E], a
// value struct holding RC fields -- rather than one RC pointer. The runtime
// used to know only pointer-sized RC elements, so dropping an [opt[str]]
// leaked every string in it, slicing or concatenating one took no
// references (the copies were released twice), and sharing one left its
// contents on non-atomic counts. Run under --mem-verify by run_tests.sh:
// any leak fails it, and --asan (tests/sanitize.sh) catches a double free.
// Also covers a map that has seen deletes: its drop used to walk the order
// array only to count, missing the last entries and reading the gaps.

import "json";

gc struct Box { v: int }

struct Pair { name: str, b: Box }

fn names(n: int) -> [opt[str]] {
    let xs: [opt[str]] = [];
    for i in 0..n {
        if i % 3 == 0 {
            let no: opt[str] = none;
            push(xs, no);
        } else {
            push(xs, some("n" + to_str(i)));
        }
    }
    return xs;
}

fn count(xs: [opt[str]]) -> int {
    let c = 0;
    for x in xs {
        guard let s = x else { continue; }
        c += len(s);
    }
    return c;
}

fn results(n: int) -> [result[str, str]] {
    let rs: [result[str, str]] = [];
    for i in 0..n {
        if i % 2 == 0 {
            push(rs, ok("ok" + to_str(i)));
        } else {
            let bad: result[str, str] = err("bad" + to_str(i));
            push(rs, bad);
        }
    }
    return rs;
}

fn pairs(n: int) -> [Pair] {
    let ps: [Pair] = [];
    for i in 0..n {
        push(ps, Pair { name: "p" + to_str(i), b: Box { v: i } });
    }
    return ps;
}

fn list_ops() -> int {
    let xs = names(30);
    let a = xs[2..10];
    let b = xs + a;
    let total = count(xs) + count(a) + count(b);
    let last = pop(b);
    guard let s = last else { return total; }
    xs[1] = some("replaced " + s);
    let no: opt[str] = none;
    xs[4] = no;
    return total + count(xs);
}

fn result_ops() -> int {
    let rs = results(20);
    let more = rs + rs[0..5];
    let n = 0;
    for r in more {
        guard let v = r else { continue; }
        n += len(v);
    }
    return n;
}

fn pair_ops() -> int {
    let ps = pairs(25);
    let qs = ps[5..15] + ps;
    let n = 0;
    for p in qs { n += p.b.v + len(p.name); }
    return n;
}

fn map_ops() -> int {
    let m: map[str]opt[str] = {};
    let pm: map[int]Pair = {};
    for i in 0..60 {
        m["k" + to_str(i)] = some("v" + to_str(i));
        pm[i] = Pair { name: "q" + to_str(i), b: Box { v: i } };
    }
    for i in 0..60 {
        if i % 4 == 0 {
            del(m, "k" + to_str(i));
            del(pm, i);
        } else if i % 4 == 1 {
            let no: opt[str] = none;
            m["k" + to_str(i)] = no;
            pm[i] = Pair { name: "r" + to_str(i), b: Box { v: i * 2 } };
        }
    }
    let n = 0;
    for k, v in m {
        guard let s = v else { continue; }
        n += len(s);
    }
    for k, p in pm { n += p.b.v; }
    return n + len(m) + len(pm);
}

fn str_map_deletes() -> int {
    let m: map[str]str = {};
    for i in 0..50 {
        m[to_str(i)] = "v" + to_str(i);
    }
    for i in 0..20 {
        del(m, to_str(i));
    }
    return len(m);
}

// Decoded maps own their string keys (they were built with key kind 1,
// which nothing released); a repeated key replaces the value and drops the
// second copy of the key.
fn json_maps() -> int {
    let t = 0;
    for i in 0..20 {
        let r: result[map[str]opt[str], str] =
            json.decode("{\"a\": \"x\", \"b\": null, \"a\": \"yy\"}");
        guard let m = r else { return -1; }
        guard let a = m["a"] else { return -2; }
        t += len(m) + len(a);
    }
    return t;
}

// Field stores through an element (gs[i].f = v, vs[i].f = v, m[k].f = v)
// were plain C assignments: the new value took no reference and the old
// one was never dropped.
gc struct G { s: str }
struct V { s: str, n: int }

fn element_fields() -> int {
    let gs: [G] = [G { s: "a" + to_str(1) }];
    let vs: [V] = [V { s: "b" + to_str(2), n: 1 }];
    let fm: map[str]V = {};
    fm["k"] = V { s: "c" + to_str(3), n: 2 };
    for i in 0..5 {
        let x = "x" + to_str(i);
        gs[0].s = x;
        vs[0].s = x;
        fm["k"].s = x;
        gs[0].s = "lit";
    }
    return len(gs[0].s) + len(vs[0].s) + len(fm["k"].s);
}

println(list_ops());
println(result_ops());
println(pair_ops());
println(map_ops());
println(str_map_deletes());
println(json_maps());
println(element_fields());
