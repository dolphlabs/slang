// An opt[T] stored into a list or map other tasks can see must be promoted
// to shared (atomic) counts first, like a plain pointer: a pool handing a
// connection to a waiter through `w.c = some(c)` once left it on
// non-atomic counts in two tasks, and it was freed while still in use.
// Also a --dev build: these stores used to name sl_hdr_of, which the
// split build's user units do not see.

gc struct Box { v: int }

gc struct Hub {
    lock: mutex,
    xs: [opt[Box]],
    m: map[str]opt[Box],
    slot: opt[Box],
}

fn worker(h: Hub, id: int, done: chan[int]) {
    let sum = 0;
    for k in 0..200 {
        let b = Box { v: id * 1000 + k };
        mutex_lock(h.lock);
        push(h.xs, some(b));
        h.m["w" + to_str(id) + "_" + to_str(k)] = some(b);
        h.slot = some(b);
        mutex_unlock(h.lock);
        // keep using b here while other tasks read it from the hub
        for j in 0..20 {
            let c = b;
            sum += c.v - c.v + 1;
        }
    }
    chan_send(done, sum);
}

fn reader(h: Hub, done: chan[int]) {
    let seen = 0;
    for k in 0..2000 {
        mutex_lock(h.lock);
        let s = h.slot;
        let n = len(h.xs);
        let last: opt[Box] = none;
        if n > 0 {
            last = h.xs[n - 1];
        }
        mutex_unlock(h.lock);
        guard let b = s else { continue; }
        guard let l = last else { continue; }
        if b.v >= 0 && l.v >= 0 {
            seen += 1;
        }
    }
    chan_send(done, seen);
}

let empty: [opt[Box]] = [];
let none_box: opt[Box] = none;
let h = Hub { lock: make_mutex(), xs: empty, m: {}, slot: none_box };
let done: chan[int] = make_chan(16);
let rdone: chan[int] = make_chan(4);
for t in 0..8 {
    spawn worker(h, t, done);
}
for t in 0..2 {
    spawn reader(h, rdone);
}
let total = 0;
for t in 0..8 {
    guard let s = chan_recv(done) else { panic("closed"); }
    total += s;
}
for t in 0..2 {
    guard let _r = chan_recv(rdone) else { panic("closed"); }
}
println(total);
println(len(h.xs));
println(len(h.m));
let sum = 0;
for x in h.xs {
    guard let b = x else { continue; }
    sum += b.v;
}
println(sum);
guard let w = h.m["w7_199"] else { panic("missing"); }
println(w.v);
