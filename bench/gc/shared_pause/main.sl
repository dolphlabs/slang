// How late a 5 ms timer fires while a graph of 100,000 objects shared by
// tasks is collected again and again. Two tasks keep relinking it, so there
// is always a suspect. Run it with and without the collector:
//
//   slangc bench/gc/shared_pause/main.sl -o /tmp/sp
//   SLANG_SHARED_CYCLES=0 /tmp/sp
//   SLANG_SHARED_CYCLES=1 SLANG_SHARED_CYCLES_AT=1 /tmp/sp
//
// The collector keeps one core busy, and any busy thread makes a timer late
// now and then. BUSY=1 has a plain task keep one busy, to compare with.

import "proc";
import "sort";
import "time";

gc struct Node {
    v: int,
    a: opt[Node],
    b: opt[Node],
    kids: [Node],
}

gc struct World {
    mu: mutex,
    root: Node,
}

fn node(v: int) -> Node { return Node { v: v, a: none, b: none, kids: [] }; }

fn build(n: int) -> Node {
    let root = node(0);
    let all: [Node] = [root];
    for i in 1..n {
        let c = node(i);
        let p = all[i / 2];
        c.a = some(p);
        push(p.kids, c);
        push(all, c);
    }
    root.b = some(all[n - 1]);
    return root;
}

fn relink(w: World, stop: chan[bool]) -> int {
    let n = 0;
    while true {
        select {
            case let x = chan_recv(stop) { return n; }
            default { n += 1; }
        }
        mutex_lock(w.mu);
        let c = w.root.kids[0];
        c.b = some(w.root);
        mutex_unlock(w.mu);
        if n % 100 == 0 { time.sleep(100000); }
    }
    return n;
}

fn burn(stop: chan[bool]) -> int {
    let x = 1;
    while true {
        for i in 0..1000000 { x = (x * 1103515245 + 12345) % 2147483648; }
        select {
            case let y = chan_recv(stop) { return x; }
            default { x += 1; }
        }
    }
    return x;
}

fn late(ticks: int) -> [int] {
    let out: [int] = [];
    for i in 0..ticks {
        let t0 = time.mono();
        time.sleep(5000000);
        push(out, ((time.mono() - t0) as int - 5000000) / 1000);
    }
    return sort.ints(out);
}

let w = World { mu: make_mutex(), root: build(100000) };
let stop: chan[bool] = make_chan(3);
let a = spawn relink(w, stop);
let b = spawn relink(w, stop);
if (proc.getenv("BUSY") ?? "") == "1" { spawn burn(stop); }
let t = spawn late(1000);
let us = join_wait(t) ?? [0];
for i in 0..3 { chan_send(stop, true); }
let n = (join_wait(a) ?? 0) + (join_wait(b) ?? 0);
let over = 0;
for v in us { if v > 1000 { over += 1; } }
println("late by us: median " + to_str(us[len(us) / 2]) + " p99 " +
        to_str(us[len(us) * 99 / 100]) + " worst " + to_str(us[len(us) - 1]) +
        ", over 1 ms " + to_str(over) + " of " + to_str(len(us)) + ", relinks " + to_str(n));
