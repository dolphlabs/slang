// to_lower, to_upper, trim, trim_start and trim_end give back the str they
// were given when there is nothing to change, with a reference of its own.
// So the result must outlive the variable it came from, in a list, a map, a
// struct or another task. With ALLOC_BUDGET_N it only repeats calls that
// change nothing (alloc_budgets.sh).
import "strings";
import "proc";

gc struct Box { name: str }

fn mk(n: int) -> str {
    return "word" + to_str(n);
}

fn all_five(s: str) -> str {
    return "[" + strings.to_lower(s) + "|" + strings.to_upper(s) + "|" + strings.trim(s) + "|" +
           strings.trim_start(s) + "|" + strings.trim_end(s) + "]";
}

// The source is dropped or replaced; the result stays.
fn outlives() {
    let kept: [str] = [];
    let seen: map[str]int = {};
    let b = Box { name: "" };
    for i in 0..3 {
        let s = mk(i);
        push(kept, strings.to_lower(s));
        push(kept, strings.trim(s));
        seen[strings.trim_end(strings.to_lower(s))] = i;
        b.name = strings.trim_start(s);
        s = "gone" + to_str(i);
    }
    println(inspect(kept) + " " + to_str(len(seen)) + " " + b.name);
    let t = mk(7);
    t = strings.trim(t);
    t = strings.to_lower(strings.trim(t));
    println(t);
    println(strings.to_lower("literal") + strings.trim("literal") + strings.to_upper("LITERAL"));
}

fn work(s: str, out: chan[str]) {
    for _ in 0..2000 {
        let a = strings.to_lower(s);
        let b = strings.trim(a);
        if b != s { chan_send(out, "wrong: " + b); return; }
    }
    chan_send(out, strings.trim(s));
}

fn shared() {
    let out: chan[str] = make_chan(4);
    let s = mk(42);
    for _ in 0..4 { spawn work(s, out); }
    s = "";
    let got = "";
    for _ in 0..4 { got = got + (chan_recv(out) ?? "none") + " "; }
    println(strings.trim(got));
}

// A letter to change at every place, across the 64-byte blocks to_lower reads.
fn every_place() {
    let bad = 0;
    for n in [1, 2, 63, 64, 65, 127, 128, 129, 200] {
        let low = strings.repeat("z", n);
        let up = strings.repeat("Z", n);
        if strings.to_lower(low) != low || strings.to_upper(up) != up { bad = bad + 1; }
        if strings.to_lower(up) != low || strings.to_upper(low) != up { bad = bad + 1; }
        for i in 0..n {
            let one = strings.slice(low, 0, i) + "Q" + strings.repeat("z", n - i - 1);
            let want = strings.slice(low, 0, i) + "q" + strings.repeat("z", n - i - 1);
            if strings.to_lower(one) != want || one == want { bad = bad + 1; }
        }
    }
    println("bad: " + to_str(bad));
}

let n = to_int(proc.getenv("ALLOC_BUDGET_N") ?? "-1") ?? -1;
if n >= 0 {
    let s = mk(1);
    let total = 0;
    for _ in 0..n {
        total = total + len(strings.trim_start(strings.trim_end(strings.trim(strings.to_lower(s)))));
    }
    if total != n * 5 { println("wrong"); }
    exit(0);
}
for s in ["", " ", " \t\r\n", "a", "A", " a", "a ", " a b ", "aZ", "@[`{", "é À", "MiXeD 123"] {
    println(all_five(s));
}
outlives();
shared();
every_place();
