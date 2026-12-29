// A small map: the map and one block for its slots. Run by
// tests/alloc_budgets.sh with ALLOC_BUDGET_N; on its own it checks that
// keys and values of every width keep their places as the map grows.
import "proc";

struct Wide { a: int, b: int, c: i8 }

fn small(i: int) -> int {
    let m: map[int]int = {};
    m[i] = i + 1;
    return m[i];
}

fn grown(n: int) {
    let tiny: map[i8]bool = {};
    let words: map[i16]float = {};
    let wide: map[int]Wide = {};
    let names: map[str]i8 = {};
    let i = 0;
    while i < n {
        tiny[i as i8] = i % 3 == 0;
        words[i as i16] = i as float / 2.0;
        wide[i] = Wide { a: i, b: 0 - i, c: i as i8 };
        names["n" + to_str(i)] = i as i8;
        i = i + 1;
    }
    let bad = 0;
    i = 0;
    while i < n {
        if tiny[i as i8] != (i % 3 == 0) { bad = bad + 1; }
        if words[i as i16] != i as float / 2.0 { bad = bad + 1; }
        let w = wide[i];
        if w.a != i || w.b != 0 - i || w.c != i as i8 { bad = bad + 1; }
        if names["n" + to_str(i)] != i as i8 { bad = bad + 1; }
        i = i + 1;
    }
    let next = 0;
    for k, v in wide {
        if k != next || v.a != next { bad = bad + 1; }
        next = next + 1;
    }
    println(to_str(len(tiny)) + " " + to_str(len(words)) + " " + to_str(len(wide)) + " " + to_str(len(names)) + " bad " + to_str(bad));
}

let n = to_int(proc.getenv("ALLOC_BUDGET_N") ?? "-1") ?? -1;
if n >= 0 {
    let i = 0;
    let sum = 0;
    while i < n { sum = sum + small(i); i = i + 1; }
    if sum < 0 { println("overflow"); }
} else {
    grown(8);
    grown(9);
    grown(100);
}
