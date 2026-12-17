// Lists and maps of RC values (opt[str], a value struct holding a str and
// a gc struct) shared across tasks: spawning promotes the hub and every
// element to atomic counts through the program's element table, and the
// workers take and drop references to them concurrently. Run under ASan by
// tests/sanitize.sh. Also spawns from inside an expression
// (push(js, spawn worker(h, id))): escape analysis used to leave h on the
// stack there, and sharing it wrote into the neighbouring stack slot.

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

// Shared across tasks with no lock: the workers only read. Spawning
// promotes the hub and everything in it to atomic counts (sl_share_arr,
// sl_share_map through the element table); each worker's reads take and
// drop references on them concurrently.
gc struct Hub { xs: [opt[str]], m: map[str]Pair }

fn worker(h: Hub, id: int) -> int {
    let n = 0;
    for k in 0..100 {
        let x = h.xs[(id * 7 + k) % len(h.xs)];
        let p = h.m["p" + to_str(k % 10)];
        guard let s = x else { continue; }
        n += len(s) + len(p.name);
    }
    return n;
}

fn shared_ops() -> int {
    let h = Hub { xs: names(40), m: {} };
    for i in 0..10 {
        h.m["p" + to_str(i)] = Pair { name: "s" + to_str(i), b: Box { v: i } };
    }
    let js: [join[int]] = [];
    for id in 0..8 {
        push(js, spawn worker(h, id));
    }
    let t = 0;
    for j in js {
        guard let got = join_wait(j) else { continue; }
        t += got;
    }
    return t;
}

println(shared_ops());
