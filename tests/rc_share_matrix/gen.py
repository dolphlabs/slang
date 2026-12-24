#!/usr/bin/env python3
"""Generates tests/rc_share_matrix/main.sl and expected.txt.

Every way a value can reach another task, for every kind of value the RC
memory system manages. A value must be on shared (atomic) counts before
another task can see it; a site that forgets leaves two tasks retaining and
releasing on non-atomic counts, a count is lost, and the value is freed
while still in use. That crashed the mysql pool (w.c = some(c), a field
store of an opt), hid in push of an opt into a shared list, and was still
there for h.p.s = v (p a value struct inside a shared h), for a field of a
shared `gc T` box, and for every store through a &mut into a shared object.

Sites (SITES below, plus the ones that hand a value over directly):
  - stores into a shared object: a field, a field of a struct it holds by
    value (also two deep), a field of a `gc T` box, *box = v, a list
    element, a field of a list element, a map value, a field of a map
    value, push;
  - the same through a &mut into it: a function that stores a field, one
    that stores the whole value, a method with a &mut receiver, a local;
  - hand-overs: chan_send, a select send arm, a spawn argument, and a
    task's result taken by join_wait.

Every site stores a value of its own. Storing one value through all of them
tests only the first: that store shares the value, and a later site that
forgets goes unnoticed.

Kinds: str, bytes, gc struct, list, map, opt[T], result[T, E], a value
struct holding RC pointers, a tagged enum, a `gc T` box; a str a native
handed back (strings.escape_html returns its argument when there is nothing
to escape, so the tasks hold one block between them); and the package
globals, a str and a bytes, which are static data every task uses at once
and no count may touch. (Globals hold only literals and cannot be
reassigned, so no value reaches another task by being stored in one. No
native keeps an argument past its call: tests/rc_native_args.)

Producers publish fresh values through every site, and go on using them,
while readers take them back out and use them, and consumers receive them on
channels and in spawned tasks. The program is deterministic in what it
prints: each line is a sum of per-value weights that Python computes here
independently.

Run tests/sanitize.sh to run it under AddressSanitizer.

Usage: python3 tests/rc_share_matrix/gen.py   (rewrites both files)
"""

import os

WORKERS = 4
ITERS = 24
READERS = 2
READS = 150
TURNS = 12  # rounds of taking and dropping references per use of a value

# kind: (slang type, make body using i, weight body using v, python weight)
KINDS = {
    "str": (
        "str",
        'return "s" + to_str(i);',
        "return len(v);",
        lambda i: len("s" + str(i)),
    ),
    "box": (
        "Box",
        "return Box { v: i, s: to_str(i) };",
        "return v.v + len(v.s);",
        lambda i: i + len(str(i)),
    ),
    "list": (
        "[str]",
        'let l: [str] = [to_str(i), "x"];\n    return l;',
        "return len(v) + len(v[0]);",
        lambda i: 2 + len(str(i)),
    ),
    "map": (
        "map[str]int",
        'let m: map[str]int = {};\n    m["k"] = i;\n    m[to_str(i)] = 1;\n    return m;',
        'return v["k"] + len(v);',
        lambda i: i + (1 if str(i) == "k" else 2),
    ),
    "opt": (
        "opt[Box]",
        "return some(Box { v: i, s: to_str(i) });",
        "guard let b = v else { return 0; }\n    return b.v + len(b.s);",
        lambda i: i + len(str(i)),
    ),
    "result": (
        "result[Box, str]",
        "return ok(Box { v: i, s: to_str(i) });",
        "guard let b = v else { return 0; }\n    return b.v + len(b.s);",
        lambda i: i + len(str(i)),
    ),
    "pair": (
        "Pair",
        'return Pair { b: Box { v: i, s: to_str(i) }, s: "p" + to_str(i) };',
        "return v.b.v + len(v.s);",
        lambda i: i + len("p" + str(i)),
    ),
    "bytes": (
        "bytes",
        'return to_bytes("b" + to_str(i));',
        "return len(v) + v[0];",
        lambda i: len("b" + str(i)) + ord("b"),
    ),
    "enum": (
        "Note",
        'if i % 2 == 0 { return Note.Text("t" + to_str(i)); }\n'
        "    return Note.Both(Box { v: i, s: to_str(i) }, to_str(i));",
        "return switch v {\n"
        "        case Note.Empty { 0 }\n"
        "        case Note.Text(s) { len(s) }\n"
        "        case Note.Both(b, s) { b.v + len(b.s) + len(s) }\n"
        "    };",
        lambda i: len("t" + str(i)) if i % 2 == 0 else i + 2 * len(str(i)),
    ),
    "gcbox": (
        "gc Pair",
        "let g: gc Pair = Pair { b: Box { v: i, s: to_str(i) }, "
        's: "p" + to_str(i) };\n    return g;',
        "return v.b.v + len(v.s);",
        lambda i: i + len("p" + str(i)),
    ),
    "native": (
        "str",
        'return strings.escape_html("n" + to_str(i));',
        "let same = strings.escape_html(v);\n    return len(same) + len(v);",
        lambda i: 2 * len("n" + str(i)),
    ),
    "gstr": (
        "str",
        "return names.TITLE;",
        "return len(v) + len(names.TITLE);",
        lambda i: 2 * len("a package title"),
    ),
    "gbytes": (
        "bytes",
        "return names.MAGIC;",
        "return len(v) + v[1] + len(names.MAGIC);",
        lambda i: 2 * 4 + ord("K"),
    ),
}

# site: (store of `v` into the hub `h` by producer `id` for value `i`,
#        read of what it stored; `r` is the reader's changing index).
# {k} is the kind.
SITES = {
    "field": ("h.f = v;", "h.f"),
    "nested": ("h.n.f = v;", "h.n.f"),
    "nested2": ("h.o.n.f = v;", "h.o.n.f"),
    "box": ("h.g.f = v;", "h.g.f"),
    "boxvar": ("let g = h.g2;\n        g.f = v;", "h.g2.f"),
    "deref": ("let g = h.g3;\n        *g = In_{k} {{ f: v, n: i }};", "h.g3.f"),
    "elem": ("h.slots[id] = v;", "h.slots[r]"),
    "elemfield": ("h.es[id].f = v;", "h.es[r].f"),
    "boxelem": ("h.gs[id].f = v;", "h.gs[r].f"),
    "map": ('h.m[to_str(i)] = v;\n        h.m["last"] = v;', 'h.m["last"]'),
    "mapfield": ('h.ms["k"].f = v;', 'h.ms["k"].f'),
    "push": ("push(h.xs, v);", "h.xs[len(h.xs) - 1]"),
    "reffield": ("put_{k}(&mut h.r1, v);", "h.r1.f"),
    "refwhole": ("set_{k}(&mut h.r2, v);", "h.r2"),
    "reflocal": ("let p = &mut h.r3;\n        p.f = v;", "h.r3.f"),
    "method": ("h.r4.keep(v);", "h.r4.f"),
    "boxmethod": ("h.g4.keep(v);", "h.g4.f"),
}


def gen_kind(k, t, make, weight):
    stores = "".join(
        f"""
        // {name}
        let v{n} = make_{k}(i);
        store_{name}_{k}(h, id, i, v{n});
        local += w_{k}(v{n});"""
        for n, name in enumerate(SITES))
    store_fns = "".join(
        f"""
fn store_{name}_{k}(h: Hub_{k}, id: int, i: int, v: {t}) {{
    mutex_lock(h.lock);
    if true {{
        {store.format(k=k)}
    }}
    mutex_unlock(h.lock);
}}
"""
        for name, (store, _) in SITES.items())
    reads = "".join(
        f"""
        mutex_lock(h.lock);
        let v{n} = {read.format(k=k)};
        mutex_unlock(h.lock);
        // used outside the lock, while producers replace what was read
        if w_{k}(v{n}) != -1 {{
            touched += 1;
        }}"""
        for n, (_, read) in enumerate(SITES.values()))
    zero = f"make_{k}(0)"
    return f"""
// ---- {k}: {t} ----------------------------------------------------------

fn make_{k}(i: int) -> {t} {{
    {make}
}}

fn weigh_{k}(v: {t}) -> int {{
    {weight}
}}

// Take and drop references while other tasks do the same: on non-atomic
// counts, one is soon lost.
fn w_{k}(v: {t}) -> int {{
    let held = [v, v];
    for t in 0..{TURNS} {{
        held[t % 2] = v;
        let a = held[0];
        held[1] = a;
    }}
    return weigh_{k}(held[1]);
}}

struct In_{k} {{
    f: {t},
    n: int,
}}

impl In_{k} {{
    fn keep(self: &mut In_{k}, v: {t}) {{
        self.f = v;
    }}
}}

struct Out_{k} {{
    n: In_{k},
}}

gc struct Hub_{k} {{
    lock: mutex,
    f: {t},
    n: In_{k},
    o: Out_{k},
    g: gc In_{k},
    g2: gc In_{k},
    g3: gc In_{k},
    g4: gc In_{k},
    slots: [{t}],
    es: [In_{k}],
    gs: [gc In_{k}],
    m: map[str]{t},
    ms: map[str]In_{k},
    xs: [{t}],
    r1: In_{k},
    r2: {t},
    r3: In_{k},
    r4: In_{k},
}}

fn in_{k}() -> In_{k} {{
    return In_{k} {{ f: {zero}, n: 0 }};
}}

fn box_{k}() -> gc In_{k} {{
    let g: gc In_{k} = in_{k}();
    return g;
}}

fn put_{k}(p: &mut In_{k}, v: {t}) {{
    p.f = v;
}}

fn set_{k}(p: &mut {t}, v: {t}) {{
    *p = v;
}}
{store_fns}
fn pass_{k}(v: {t}) -> {t} {{
    return v;
}}

fn produce_{k}(h: Hub_{k}, id: int, ch: chan[{t}], sel: chan[{t}],
               sinks: chan[int], done: chan[int]) {{
    let local = 0;
    for k in 0..{ITERS} {{
        let i = id * 1000 + k;{stores}
        let sent = make_{k}(i);
        chan_send(ch, sent);
        local += w_{k}(sent);
        let chosen = make_{k}(i);
        select {{
            case chan_send(sel, chosen) {{ }}
        }}
        local += w_{k}(chosen);
        let given = make_{k}(i);
        spawn sink_{k}(given, sinks);
        local += w_{k}(given);
        let passed = make_{k}(i);
        let j = spawn pass_{k}(passed);
        local += w_{k}(passed);
        guard let back = join_wait(j) else {{ panic("join"); }}
        local += w_{k}(back);
    }}
    chan_send(done, local);
}}

fn sink_{k}(v: {t}, out: chan[int]) {{
    chan_send(out, w_{k}(v));
}}

fn consume_{k}(ch: chan[{t}], n: int, out: chan[int]) {{
    let sum = 0;
    for j in 0..n {{
        guard let v = chan_recv(ch) else {{ panic("closed"); }}
        sum += w_{k}(v);
    }}
    chan_send(out, sum);
}}

fn read_{k}(h: Hub_{k}, first: int, out: chan[int]) {{
    let touched = 0;
    for j in 0..{READS} {{
        let r = (first + j) % {WORKERS};{reads}
    }}
    chan_send(out, touched);
}}

fn hub_{k}() -> Hub_{k} {{
    let slots: [{t}] = [];
    let es: [In_{k}] = [];
    let gs: [gc In_{k}] = [];
    for t in 0..{WORKERS} {{
        push(slots, {zero});
        push(es, in_{k}());
        push(gs, box_{k}());
    }}
    let m: map[str]{t} = {{}};
    m["last"] = {zero};
    let ms: map[str]In_{k} = {{}};
    ms["k"] = in_{k}();
    let xs: [{t}] = [];
    push(xs, {zero});
    return Hub_{k} {{
        lock: make_mutex(), f: {zero}, n: in_{k}(),
        o: Out_{k} {{ n: in_{k}() }},
        g: box_{k}(), g2: box_{k}(), g3: box_{k}(), g4: box_{k}(),
        slots: slots, es: es, gs: gs, m: m, ms: ms, xs: xs,
        r1: in_{k}(), r2: {zero}, r3: in_{k}(), r4: in_{k}(),
    }};
}}

fn run_{k}() {{
    let h = hub_{k}();
    let ch: chan[{t}] = make_chan({WORKERS * ITERS});
    let sel: chan[{t}] = make_chan({WORKERS * ITERS});
    let sinks: chan[int] = make_chan({WORKERS * ITERS});
    let done: chan[int] = make_chan({WORKERS});
    let outs: chan[int] = make_chan(4);
    let reads: chan[int] = make_chan({READERS});
    spawn consume_{k}(ch, {WORKERS * ITERS}, outs);
    spawn consume_{k}(sel, {WORKERS * ITERS}, outs);
    for r in 0..{READERS} {{
        spawn read_{k}(h, r, reads);
    }}
    for t in 0..{WORKERS} {{
        spawn produce_{k}(h, t, ch, sel, sinks, done);
    }}
    let produced = sum_{k}(done, {WORKERS});
    let consumed = sum_{k}(outs, 2);
    let sunk = sum_{k}(sinks, {WORKERS * ITERS});
    let touched = sum_{k}(reads, {READERS});
    let pushed = 0;
    for x in h.xs {{
        pushed += w_{k}(x);
    }}
    let mapped = 0;
    for t in 0..{WORKERS} {{
        for k in 0..{ITERS} {{
            mapped += w_{k}(h.m[to_str(t * 1000 + k)]);
        }}
    }}
    let slotted = 0;
    for t in 0..{WORKERS} {{
        slotted += w_{k}(h.slots[t]) + w_{k}(h.es[t].f) + w_{k}(h.gs[t].f);
    }}
    println("{k} produced " + to_str(produced) + " consumed " + to_str(consumed) +
            " sunk " + to_str(sunk));
    println("{k} pushed " + to_str(pushed) + " mapped " + to_str(mapped) +
            " slotted " + to_str(slotted) + " read " + to_str(touched));
}}

fn sum_{k}(from: chan[int], n: int) -> int {{
    let sum = 0;
    for j in 0..n {{
        guard let s = chan_recv(from) else {{ panic("closed"); }}
        sum += s;
    }}
    return sum;
}}
"""


def main():
    here = os.path.dirname(os.path.abspath(__file__))
    parts = [
        "// Generated by gen.py in this directory: edit that, then run\n"
        "// python3 tests/rc_share_matrix/gen.py. gen.py says what this tests.\n",
        'import "names";\nimport "strings";\n\n',
        "gc struct Box { v: int, s: str }\n",
        "// A value struct holding RC pointers.\nstruct Pair { b: Box, s: str }\n",
        "enum Note { Empty, Text(str), Both(Box, str) }\n",
    ]
    expected = []
    for k, (t, make, weight, pyw) in KINDS.items():
        parts.append(gen_kind(k, t, make, weight))
        total = sum(pyw(t_ * 1000 + i) for t_ in range(WORKERS)
                    for i in range(ITERS))
        # one use at every site, four hand-overs, and the joined result
        produced = total * (len(SITES) + 5)
        slotted = 3 * sum(pyw(t_ * 1000 + ITERS - 1) for t_ in range(WORKERS))
        expected.append(f"{k} produced {produced} consumed {2 * total} sunk {total}")
        expected.append(f"{k} pushed {total + pyw(0)} mapped {total} "
                        f"slotted {slotted} read {READERS * READS * len(SITES)}")
    parts.append("\n// ---- main ----\n")
    for k in KINDS:
        parts.append(f"run_{k}();\n")
    with open(os.path.join(here, "main.sl"), "w") as f:
        f.write("".join(parts))
    with open(os.path.join(here, "expected.txt"), "w") as f:
        f.write("\n".join(expected) + "\n")


if __name__ == "__main__":
    main()
