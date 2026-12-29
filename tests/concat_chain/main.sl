// a + b + c + ... is joined in one go, after every operand has run: the
// order they run in, what each one reads, and chains longer than one join
// takes. With ALLOC_BUDGET_N it only repeats one chain (alloc_budgets.sh).
import "proc";

enum Color { Red, Green }

gc struct Box { name: str, log: [str] }

fn note(b: Box, s: str) -> str {
    push(b.log, s);
    return s;
}

// replaces what an operand before it has read
fn rename(b: Box, to: str) -> str {
    b.name = to + "!";
    return to;
}

fn swap(s: &mut str) -> str {
    *s = "new" + to_str(len(*s));
    return "/";
}

fn chain(a: str, b: str, n: int) -> str {
    return "[" + a + "] " + b + " #" + to_str(n);
}

fn order() {
    let b = Box { name: "", log: [] };
    let s = note(b, "a") + note(b, "b") + (note(b, "c") + note(b, "d")) + note(b, "e");
    let seen = "";
    for l in b.log { seen = seen + l; }
    println(s + " " + seen);
}

fn held() {
    let b = Box { name: "first" + to_str(1), log: [] };
    println(b.name + "," + rename(b, "x" + to_str(2)) + "," + b.name + "," + rename(b, "y") + "," + b.name);
    let s = "old" + to_str(3);
    let t = s + ":" + swap(&mut s);
    println(t + s);
    let xs = ["p" + to_str(1), "q" + to_str(2)];
    println(xs[0] + "-" + pop(xs) + "-" + pop(xs) + "-" + to_str(len(xs)));
}

fn mixed() {
    let c = Color.Green;
    println("n=" + 7 + " u=" + (250 as u8) + " f=" + 1.5 + " b=" + true + " e=" + c + " " + (1 + 2) + "." + (0 - 4));
    println("" + "" + "" + "");
    println("é" + "→" + "\t|" + "");
}

fn long(d: str) {
    let s = d + "1" + d + "2" + d + "3" + d + "4" + d + "5" + d + "6" + d + "7" + d + "8" + d + "9" + d + "10" +
            d + "11" + d + "12" + d + "13" + d + "14" + d + "15" + d + "16" + d + "17" + d + "18";
    println(s);
    println(d + ("1" + (d + ("2" + (d + ("3" + (d + ("4" + (d + ("5" + (d + ("6" + (d + ("7" + (d + ("8" + (d + ("9" + (d + "0")))))))))))))))))));
}

let n = to_int(proc.getenv("ALLOC_BUDGET_N") ?? "-1") ?? -1;
if n >= 0 {
    let i = 0;
    let sum = 0;
    while i < n { sum = sum + len(chain("info", "ada", i)); i = i + 1; }
    if sum < 0 { println("overflow"); }
} else {
    println(chain("info", "ada", 12));
    order();
    held();
    mixed();
    long("." + to_str(0));
}
