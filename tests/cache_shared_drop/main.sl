// A cache used from several tasks, then cleared, filled again and
// dropped. Under --mem-verify (the leak sweep) nothing may be left.
//
// The LRU list used to be entries pointing at each other (prev/next): a
// cycle, freed only by the cycle collector, which never trial-deletes a
// shared object. So once the cache had crossed a spawn, clear() and
// dropping the cache both kept every entry and its key.
import "cache";

fn churn(c: cache.Cache[int], id: int) -> int {
    let n = 0;
    for i in 0..2000 {
        let k = "k" + to_str((i * 7 + id * 13) % 300);
        if i % 3 == 0 {
            cache.put(c, k, i);
        } else if (cache.get(c, k) ?? -1) >= 0 {
            n += 1;
        }
    }
    return n;
}

fn shared(id: int) -> cache.Cache[int] {
    let o = cache.options();
    o.max_entries = 128;
    o.shards = 4;
    let cr: result[cache.Cache[int], str] = cache.new(o);
    guard let c = cr else |e| { panic(e); }
    let hs: [join[int]] = [];
    for t in 0..4 {
        push(hs, spawn churn(c, id + t));
    }
    for h in hs { join_wait(h); }
    return c;
}

// Dropped full, never cleared.
fn dropped() -> int {
    let c = shared(100);
    return cache.len_of(c);
}

fn run() -> int {
    let c = shared(0);
    let before = cache.len_of(c);
    cache.clear(c);
    let after_clear = cache.len_of(c);
    for i in 0..100 { cache.put(c, "again" + to_str(i), i); }
    println("before clear " + to_str(before) + ", after " + to_str(after_clear) + ", refilled " + to_str(cache.len_of(c)));
    return cache.len_of(c);
}

println(run());
println(dropped());
