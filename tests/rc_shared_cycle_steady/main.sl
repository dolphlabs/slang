// A long-running program that keeps making shared cycles: the collector has
// to keep up with them, not only clear them at the end. tests/run_tests.sh
// reads the most blocks that were live at once.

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

let n = 0;
for i in 0..30000 { n += round(i); }
println(n);
