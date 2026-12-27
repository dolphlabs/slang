// A long-running program that keeps making shared cycles: the collector has
// to keep up with them, not only clear them at the end. Then one that keeps
// a ring of linked objects and makes short-lived ones that refer to it, as a
// server's requests do its connection: none is garbage in a cycle, and what
// is dead must not wait for a collection that comes ever later.
// tests/run_tests.sh reads the most blocks that were live at once.

gc struct Peer {
    v: int,
    other: opt[Peer],
    inbox: chan[Peer],
}

fn see(p: Peer) -> int { return p.v; }

fn round(i: int) -> int {
    let a = Peer { v: i, other: none, inbox: make_chan(1) };
    let b = Peer { v: 1, other: some(a), inbox: make_chan(1) };
    a.other = some(b);
    chan_send(b.inbox, a);
    let h = spawn see(b);
    return join_wait(h) ?? 0;
}

fn ring(n: int) -> [Peer] {
    let all: [Peer] = [];
    for i in 0..n { push(all, Peer { v: i, other: none, inbox: make_chan(1) }); }
    for i in 0..n { all[i].other = some(all[(i + 1) % n]); }
    return all;
}

fn visit(all: [Peer], ch: chan[Peer], i: int) -> int {
    let p = Peer { v: 1, other: some(all[i % len(all)]), inbox: all[i % len(all)].inbox };
    chan_send(ch, p);
    let got = chan_recv(ch);
    all[i % len(all)].other = some(all[(i + 1) % len(all)]);
    return p.v;
}

let n = 0;
for i in 0..30000 { n += round(i); }
println(n);

let all = ring(1000);
let ch: chan[Peer] = make_chan(1);
for i in 0..len(all) { chan_send(ch, all[i]); let got = chan_recv(ch); }
let m = 0;
for i in 0..1000000 { m += visit(all, ch, i); }
println(m);
