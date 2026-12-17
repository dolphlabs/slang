#!/usr/bin/env python3
"""Generates tests/rc_share_matrix/main.sl and expected.txt.

Every way a value can reach another task, for every kind of value the RC
memory system manages. A value must be on shared (atomic) counts before
another task can see it; a site that forgets leaves two tasks retaining and
releasing on non-atomic counts, a count is lost, and the value is freed
while still in use. That crashed the mysql pool (w.c = some(c), a field
store of an opt) and hid in push of an opt into a shared list.

Sites: field store, list index store, map store, push, chan_send, a select
send arm, and a spawn argument. Kinds: str, gc struct, list, map, opt[T],
result[T, E], and a value struct holding RC pointers.

Producers publish fresh values through every site while readers take them
back out and use them, and consumers receive them on channels and in
spawned tasks. The program is deterministic in what it prints: each line is
a sum of per-value weights that Python computes here independently.

Run tests/sanitize.sh to run it under AddressSanitizer.

Usage: python3 tests/rc_share_matrix/gen.py   (rewrites both files)
"""

import os

WORKERS = 4
ITERS = 40
READERS = 2
READS = 300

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
}


def gen_kind(k, t, make, weight):
    return f"""
// ---- {k}: {t} ----------------------------------------------------------

fn make_{k}(i: int) -> {t} {{
    {make}
}}

fn w_{k}(v: {t}) -> int {{
    {weight}
}}

gc struct Hub_{k} {{
    lock: mutex,
    f: {t},
    slots: [{t}],
    m: map[str]{t},
    xs: [{t}],
}}

fn produce_{k}(h: Hub_{k}, id: int, ch: chan[{t}], sel: chan[{t}],
               sinks: chan[int], done: chan[int]) {{
    let local = 0;
    for k in 0..{ITERS} {{
        let i = id * 1000 + k;
        let v = make_{k}(i);
        mutex_lock(h.lock);
        h.f = v;
        h.slots[id] = v;
        h.m[to_str(i)] = v;
        push(h.xs, v);
        mutex_unlock(h.lock);
        chan_send(ch, v);
        select {{
            case chan_send(sel, v) {{ }}
        }}
        spawn sink_{k}(v, sinks);
        local += w_{k}(v);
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

fn read_{k}(h: Hub_{k}, r: int, out: chan[int]) {{
    let touched = 0;
    for j in 0..{READS} {{
        mutex_lock(h.lock);
        let a = h.f;
        let b = h.slots[(r + j) % {WORKERS}];
        let n = len(h.xs);
        let c = h.f;
        if n > 0 {{
            c = h.xs[n - 1];
        }}
        mutex_unlock(h.lock);
        // used outside the lock, while producers replace what was read
        if w_{k}(a) + w_{k}(b) + w_{k}(c) != -1 {{
            touched += 1;
        }}
    }}
    chan_send(out, touched);
}}

fn run_{k}() {{
    let empty_slots: [{t}] = [];
    let empty_xs: [{t}] = [];
    let h = Hub_{k} {{ lock: make_mutex(), f: make_{k}(-1),
                       slots: empty_slots, m: {{}}, xs: empty_xs }};
    for t in 0..{WORKERS} {{
        push(h.slots, make_{k}(-1));
    }}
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
    let produced = 0;
    for t in 0..{WORKERS} {{
        guard let s = chan_recv(done) else {{ panic("closed"); }}
        produced += s;
    }}
    let consumed = 0;
    for t in 0..2 {{
        guard let s = chan_recv(outs) else {{ panic("closed"); }}
        consumed += s;
    }}
    let sunk = 0;
    for t in 0..{WORKERS * ITERS} {{
        guard let s = chan_recv(sinks) else {{ panic("closed"); }}
        sunk += s;
    }}
    let touched = 0;
    for r in 0..{READERS} {{
        guard let s = chan_recv(reads) else {{ panic("closed"); }}
        touched += s;
    }}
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
    for x in h.slots {{
        slotted += w_{k}(x);
    }}
    println("{k} produced " + to_str(produced) + " consumed " + to_str(consumed) +
            " sunk " + to_str(sunk));
    println("{k} pushed " + to_str(pushed) + " mapped " + to_str(mapped) +
            " slotted " + to_str(slotted) + " read " + to_str(touched));
}}
"""


def main():
    here = os.path.dirname(os.path.abspath(__file__))
    parts = [
        "// Generated by gen.py in this directory: edit that, then run\n"
        "// python3 tests/rc_share_matrix/gen.py. gen.py says what this tests.\n",
        "gc struct Box { v: int, s: str }\n",
        "// A value struct holding RC pointers.\nstruct Pair { b: Box, s: str }\n",
    ]
    expected = []
    for k, (t, make, weight, pyw) in KINDS.items():
        parts.append(gen_kind(k, t, make, weight))
        total = sum(pyw(t_ * 1000 + i) for t_ in range(WORKERS)
                    for i in range(ITERS))
        consumed = 2 * total
        slotted = sum(pyw(t_ * 1000 + ITERS - 1) for t_ in range(WORKERS))
        expected.append(f"{k} produced {total} consumed {consumed} sunk {total}")
        expected.append(f"{k} pushed {total} mapped {total} "
                        f"slotted {slotted} read {READERS * READS}")
    parts.append("\n// ---- main ----\n")
    for k in KINDS:
        parts.append(f"run_{k}();\n")
    with open(os.path.join(here, "main.sl"), "w") as f:
        f.write("".join(parts))
    with open(os.path.join(here, "expected.txt"), "w") as f:
        f.write("\n".join(expected) + "\n")


if __name__ == "__main__":
    main()
