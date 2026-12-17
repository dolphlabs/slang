// Channels, mutexes and joins are reference counted like any other heap
// value. They used to be raw blocks nothing released: make_chan leaked two
// blocks, make_mutex one, every spawn's join one or two. Run under
// --mem-verify by run_tests.sh (zero live blocks at exit) and under ASan
// by tests/sanitize.sh.

gc struct Box { v: int }

struct Pair { name: str, b: Box }

gc struct Hub { lock: mutex, total: int, inbox: chan[Pair] }

fn name(i: int) -> str {
    return "n" + to_str(i);
}

// A channel dropped with values still queued releases them.
fn queued() -> int {
    let c: chan[Pair] = make_chan(16);
    let o: chan[opt[str]] = make_chan(4);
    for i in 0..10 {
        chan_send(c, Pair { name: name(i), b: Box { v: i } });
    }
    chan_send(o, some(name(99)));
    guard let first = chan_recv(c) else { return -1; }
    return first.b.v + len(first.name);
}

fn add(h: Hub, n: int) -> int {
    for i in 0..n {
        mutex_lock(h.lock);
        h.total += 1;
        mutex_unlock(h.lock);
        chan_send(h.inbox, Pair { name: name(i), b: Box { v: i } });
    }
    return n;
}

// A struct holding a mutex and a channel, shared by several tasks, each
// with its own join; the joins live in a list.
fn hub() -> int {
    let h = Hub { lock: make_mutex(), total: 0, inbox: make_chan(64) };
    let js: [join[int]] = [];
    for i in 0..4 {
        push(js, spawn add(h, 10));
    }
    let got = 0;
    for j in js {
        guard let n = join_wait(j) else { continue; }
        got += n;
    }
    let drained = 0;
    for k in 0..got {
        guard let p = chan_recv(h.inbox) else { break; }
        drained += len(p.name) - len(p.name) + 1;
    }
    return h.total + got + drained;
}

fn greet(i: int) -> str {
    return "hello " + name(i);
}

// join_wait hands out a reference of its own: waiting twice reads the
// same live value, and the join keeps its own until it is dropped.
fn twice() -> int {
    let j = spawn greet(7);
    guard let a = join_wait(j) else { return -1; }
    guard let b = join_wait(j) else { return -2; }
    return len(a) + len(b);
}

fn boom(i: int) -> str {
    let xs = [1, 2, 3];
    return to_str(xs[i]);
}

// A panicking task drops its reference to its join too, and the join's
// error is read out twice.
fn panics() -> int {
    let j = spawn boom(10);
    guard let v = join_wait(j) else let e = err_of(join_wait(j)) {
        return len(e) - len(e) + 1;
    }
    return len(v);
}

println(queued());
println(hub());
println(twice());
println(panics());
