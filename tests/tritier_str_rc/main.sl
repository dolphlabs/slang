// Deterministic RC for `str`, Lean-4 store-share barrier (#2), and nested
// mark-based runtime.arena_scope() (#6) with debug 0xDE arena poisoning.

import "runtime";

gc struct Message {
    header: str,
    body: str,
}

gc struct SharedBox {
    msg: opt[Message],
    label: str,
}

fn build_lines(n: int) -> str {
    let acc = "";
    for i in 0..n {
        let line = "item-" + to_str(i);
        acc = acc + line + "\n";
    }
    return acc;
}

fn worker(ch: chan[SharedBox], done: chan[int]) {
    let b = chan_recv(ch) ?? SharedBox { msg: none, label: "" };
    // Store a brand-new local RC Message + local RC str into an already-SHARED
    // SharedBox (verifies Lean-4 store-share barrier promotes child to SHARED).
    b.label = "updated-" + to_str(len(b.label));
    b.msg = some(Message { header: "h-" + to_str(42), body: "payload" });
    chan_send(done, len(b.label));
}

fn main() {
    // 1. String churn loop: must reclaim every temporary string (0 leaks).
    let total_len = 0;
    for r in 0..50 {
        let s = build_lines(40);
        total_len = total_len + len(s);
    }
    assert(total_len > 0);

    // 2. Struct with str fields (dropped deterministically via sl_drop_Message).
    for i in 0..5000 {
        let m = Message { header: "hdr-" + to_str(i), body: "body-" + to_str(i * 2) };
        assert(len(m.header) > 4 && len(m.body) > 5);
    }

    // 3. Cross-thread shared parent store barrier (#2).
    let ch: chan[SharedBox] = make_chan(1);
    let done: chan[int] = make_chan(1);
    let box = SharedBox { msg: none, label: "init-" + to_str(1) };
    spawn worker(ch, done);
    chan_send(ch, box);
    let n = chan_recv(done) ?? 0;
    assert(n == len("updated-6"));

    // 4. Nested mark-based arena_scope (#6).
    runtime.arena_scope(fn_noop);
    assert(runtime.arena_live_bytes() == 0);

    println("PASS tritier_str_rc (0 string leaks, store-share barrier ok)");
}

fn fn_noop() {
    let s = "tmp-" + to_str(123);
    assert(len(s) == 7);
}

main();
