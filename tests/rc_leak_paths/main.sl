// Ownership paths that leaked under reference counting, each run in a
// loop. Run under --mem-verify by run_tests.sh: zero live blocks at exit.
// The 2026-12-17 leak sweep found each of these (see mem-roadmap.md).
import "json";
import "strings";
import "compress";
import "pg";
import "builder";

gc struct Box { name: str, items: [int] }

fn mk(n: int) -> Box {
    return Box { name: "box" + to_str(n), items: [n, n + 1] };
}

impl Box {
    fn total(self: Box, other: Box) -> int {
        return len(self.name) + len(other.name) + len(self.items);
    }
}

// a temporary receiver and argument of a method call
fn methods() -> int {
    let t = 0;
    for i in 0..50 { t += mk(i).total(mk(i + 1)); }
    return t;
}

gc struct Rec { id: int, name: str, tags: [str] }
gc struct Node { v: int, next: opt[Node] }

// decoded structs, a rejected input part-way, a deep parse error
fn decodes() -> int {
    let t = 0;
    for i in 0..30 {
        let r: result[Rec, str] = json.decode("{\"id\": 1, \"name\": \"n\", \"tags\": [\"a\", \"b\"]}");
        guard let rec = r else { return -1; }
        t += len(rec.tags);
        let bad: result[Rec, str] = json.decode("{\"id\": 1, \"name\": \"n\", \"tags\": [\"a\", 2]}");
        if let x = bad { t += 100; }
        let deep: result[Node, str] = json.decode("{\"v\":1,\"next\":{\"v\":2,\"next\":{\"v\":\"x\"}}}");
        guard let d = deep else let e = err_of(deep) { t += 1; continue; }
        t += d.v;
    }
    return t;
}

// encode and inspect grow their builders
fn encodes() -> int {
    let t = 0;
    for i in 0..30 {
        let r = Rec { id: i, name: "name-" + to_str(i), tags: ["x", "y", "z"] };
        t += len(json.encode(r)) + len(inspect(r));
    }
    return t;
}

enum Shape { Dot, Label(str, [int],) }

fn shape(i: int) -> Shape { return Shape.Label("s" + to_str(i), [i]); }

// enum payloads in locals and lists; switch on a fresh scrutinee
fn enums() -> int {
    let t = 0;
    for i in 0..30 {
        let xs: [Shape] = [shape(i), Shape.Dot];
        t += len(xs);
        switch shape(i) {
            case Shape.Label(s, ns) { t += len(s) + len(ns); }
            default { t += 0; }
        }
        let n = switch shape(i) { case Shape.Label(s, ns) { s } default { "" } };
        t += len(n);
    }
    return t;
}

fn work(i: int) -> str { return "w" + to_str(i); }

// a discarded push on a fresh list; join_wait on a fresh spawn; select
fn misc() -> int {
    let t = 0;
    let full: chan[str] = make_chan(1);
    chan_send(full, "x");
    let q: chan[str] = make_chan(64);
    for i in 0..30 {
        push(["pad"], "p" + to_str(i));
        guard let s = join_wait(spawn work(i)) else { continue; }
        t += len(s);
        chan_send(q, "q" + to_str(i));
        select {
            case chan_send(full, "item-" + to_str(i)) { t += 1000; }
            default { t += 1; }
        }
        select {
            case let got = chan_recv(q) { if let g = got { t += len(g); } }
            default { t += 0; }
        }
    }
    return t;
}

// zstd/brotli/lz4 scratch buffers
fn compresses() -> int {
    let payload = to_bytes("payload payload payload payload payload payload");
    let t = 0;
    for i in 0..10 {
        let z = compress.zstd(payload);
        guard let zb = z else { return -1; }
        let u = compress.unzstd(zb, 1000000);
        guard let ub = u else { return -2; }
        let b = compress.brotli(payload);
        guard let bb = b else { return -3; }
        let l = compress.lz4(payload);
        guard let lb = l else { return -4; }
        t += len(ub) + len(bb) - len(bb) + len(lb) - len(lb);
    }
    return t;
}

// a parameter the body reassigns owns what it holds from then on
fn grow(buf: bytes, n: int) -> bytes {
    for i in 0..n {
        buf = buf + b"-";
    }
    return buf;
}

fn label(s: str, n: int) -> str {
    if n > 1 {
        s = s + "!";
    }
    return s;
}

fn params() -> int {
    let t = 0;
    for i in 0..30 {
        t += len(grow(to_bytes("x"), 3)) + len(label("y" + to_str(i), 2));
    }
    return t;
}

// pg.rows_as: its column map, and a failed decode's rows
fn pgrows(names: [str], types: [int], cells: [opt[bytes]]) -> pg.Rows {
    let data = builder.new_bytes();
    let locs: [int] = [];
    let lens: [int] = [];
    let offset = 0;
    for cell in cells {
        push(locs, offset);
        if let b = cell { push(lens, len(b)); data.write(b); offset += len(b); }
        else { push(lens, -1); }
    }
    return pg.Rows { columns: names, types: types, binary_results: false,
        count: len(cells) / len(names), affected: 0, tag: "SELECT", chunks: [data.finish()],
        locs: locs, lens: lens, chunk_gen: 0, stream: 0, done: true };
}

struct Person { id: int, name: str }

fn rowsets() -> int {
    let t = 0;
    let input = pgrows(["name", "id"], [25, 20], [some(b"Ada"), some(b"42"), some(b"Lin"), some(b"x")]);
    for i in 0..30 {
        let r: result[[Person], str] = pg.rows_as(input);
        guard let ps = r else let e = err_of(r) { t += 1; continue; }
        t += len(ps);
    }
    return t;
}

// a fresh list or map iterated directly; json.decode of a temporary;
// bytes and timestamp fields decoded from json; an `own` struct's fields
gc struct Blob { data: bytes }
struct OwnText { id: int, text: str }

fn fresh_map(i: int) -> map[str]str {
    let m: map[str]str = {};
    m["k" + to_str(i)] = "v" + to_str(i);
    return m;
}

fn take_own(p: own OwnText) -> int { return len(p.text); }

fn iters() -> int {
    let t = 0;
    for i in 0..30 {
        for p in strings.split("a,bb,stop,c", ",") {
            if p == "stop" { break; }
            t += len(p);
        }
        for k, v in fresh_map(i) { t += len(k) + len(v); }
        let line = "INFO {\"data\":\"aGVsbG8=\"}";
        let r: result[Blob, str] = json.decode(strings.slice(line, 5, len(line)));
        guard let b = r else { return -1; }
        t += len(b.data);
        let op: own OwnText = OwnText { id: i, text: "own-" + to_str(i) };
        t += take_own(op);
    }
    return t;
}

println(methods());
println(decodes());
println(encodes());
println(enums());
println(misc());
println(compresses());
println(params());
println(rowsets());
println(iters());
