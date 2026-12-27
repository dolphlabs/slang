// A library whose calls leave shared cycles behind (tests/lib/run.sh).

gc struct Peer {
    v: int,
    other: opt[Peer],
}

fn see(p: Peer) -> int { return p.v; }

pub extern fn cycles_make(n: i32) -> i32 {
    let s = 0;
    for i in 0..(n as int) {
        let a = Peer { v: 1, other: none };
        let b = Peer { v: i, other: some(a) };
        a.other = some(b);
        let h = spawn see(a);
        s += join_wait(h) ?? 0;
    }
    return s as i32;
}
