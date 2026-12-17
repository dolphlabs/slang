// Deterministic RC for value structs, opt[T], and result[T, E] holding RC
// fields (the exact Autobahn WebSocket pattern: result[opt[Frame], str]
// holding large `bytes` payloads). Verifies 0 leaks under --mem-verify.

struct Frame {
    kind: int,
    data: bytes,
    tag: str,
}

fn recv_frame(i: int) -> result[opt[Frame], str] {
    if i < 0 {
        return err("neg-" + to_str(i));
    }
    let raw = "payload-" + to_str(i) + "-0123456789abcdef";
    let payload = to_bytes(raw);
    let f = Frame { kind: i % 3, data: payload, tag: "tag-" + to_str(i) };
    return ok(some(f));
}

fn main() {
    let total = 0;
    for i in 0..2000 {
        let mr = recv_frame(i);
        guard let got = mr else { continue; }
        guard let f = got else { continue; }
        total = total + len(f.data) + len(f.tag);
    }
    assert(total > 0);

    // Also test err path and if-let unwrapping.
    let er = recv_frame(-5);
    if let _v = er {
        assert(false);
    } else |e| {
        assert(e == "neg--5");
    }

    println("PASS tritier_val_rc (2000 result[opt[Frame], str] iters, 0 leaks)");
}

main();
