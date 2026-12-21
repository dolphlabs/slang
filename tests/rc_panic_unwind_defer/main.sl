// A panic runs the defers of every frame it leaves, innermost frame first
// and each frame's defers last-registered first, before that frame's locals
// are dropped -- the order a normal return runs them in. A defer that
// panics in turn does not stop the frame's other defers (as in Go), and
// none runs twice. Run under --mem-verify by run_tests.sh (no RC block
// left: the defers' saved arguments are released too) and ASan by
// tests/sanitize.sh.

struct Rec {
    name: str,
    tags: [str],
}

fn label(i: int) -> str {
    return "v" + to_str(i);
}

fn note(ch: chan[str], s: str) {
    chan_send(ch, s);
}

fn note_len(ch: chan[str], r: &Rec) {
    chan_send(ch, "r" + to_str(len(r.name)));
}

fn boom(ch: chan[str]) {
    chan_send(ch, "x");
    panic("a defer panics");
}

// two defers with saved string arguments, one borrowing a local the
// panic has not dropped yet
fn plain(ch: chan[str], i: int, fail: bool) -> int {
    let tag = label(i);
    defer note(ch, "a" + tag);
    let r = Rec { name: label(i * 10), tags: [tag] };
    defer note_len(ch, &r);
    if fail {
        panic("plain " + tag);
    }
    return len(tag);
}

// the second defer panics: the first still runs
fn twice(ch: chan[str], fail: bool) -> int {
    defer note(ch, "first");
    defer boom(ch);
    if fail {
        panic("body");
    }
    return 1;
}

fn inner(ch: chan[str], i: int) -> int {
    defer note(ch, "inner");
    let own_box: own Rec = Rec { name: label(i), tags: [] };
    if i >= 0 {
        panic("inner " + own_box.name);
    }
    return 0;
}

// frames: the inner frame's defers run before the outer's
fn outer(ch: chan[str], i: int) -> int {
    defer note(ch, "outer");
    return inner(ch, i) + 1;
}

fn drain(ch: chan[str]) -> str {
    let out = "";
    let more = true;
    while more {
        select {
            case let got = chan_recv(ch) {
                if let t = got {
                    out = out + t + ",";
                } else {
                    more = false;
                }
            }
            default {
                more = false;
            }
        }
    }
    return out;
}

fn run() -> str {
    let report = "";
    let oks = 0;
    let fails = 0;
    for i in 0..200 {
        let ch: chan[str] = make_chan(16);
        let h = spawn plain(ch, i, i % 2 == 0);
        if let v = join_wait(h) {
            oks += 1;
        } else {
            fails += 1;
        }
        let got = drain(ch);
        if i < 2 {
            report = report + got + "\n";
        }
        let ch2: chan[str] = make_chan(16);
        let h2 = spawn twice(ch2, i % 3 != 2);
        if let v = join_wait(h2) {
            oks += 1;
        } else {
            fails += 1;
        }
        let got2 = drain(ch2);
        if i < 3 {
            report = report + got2 + "\n";
        }
        let ch3: chan[str] = make_chan(16);
        let h3 = spawn outer(ch3, i);
        if let v = join_wait(h3) {
            oks += 1;
        } else {
            fails += 1;
        }
        let got3 = drain(ch3);
        if i == 0 {
            report = report + got3 + "\n";
        }
    }
    return report + "ok " + to_str(oks) + ", failed " + to_str(fails);
}

println(run());
