import "strings";
import "time";

// Several tasks in join_wait on one join. All of them are woken, and the
// result or the panic message they all read is safe to hold and drop from
// each of them at once.

struct Item { name: str }

fn number(i: int) -> int { time.sleep(1000000); return i; }
fn text(i: int) -> str { time.sleep(1000000); return "task " + to_str(i); }
fn items(i: int) -> [Item] {
    time.sleep(1000000);
    return [Item { name: "a" + to_str(i) }, Item { name: "b" + to_str(i) }];
}
fn boom(i: int) -> int {
    time.sleep(1000000);
    if i >= 0 { panic("task " + to_str(i) + " gave up"); }
    return i;
}

fn wait_number(j: join[int]) -> int { return join_wait(j) ?? -1000000; }

fn wait_text(j: join[str], n: int) -> int {
    let total = 0;
    for i in 0..n {
        let s = join_wait(j) ?? "";
        let held = [s, s];
        total += len(held[1]);
    }
    return total;
}

fn wait_items(j: join[[Item]], n: int) -> int {
    let total = 0;
    for i in 0..n {
        let none_made: [Item] = [];
        let l = join_wait(j) ?? none_made;
        for it in l { let held = [it, it]; total += len(held[1].name); }
    }
    return total;
}

fn wait_boom(j: join[int], n: int) -> int {
    let total = 0;
    for i in 0..n {
        let r: result[int, str] = join_wait(j);
        guard let v = r else |e| {
            let held = [e, e];
            if strings.has_prefix(held[1], "task ") { total += 1; } // " at file:line" follows
            continue;
        }
    }
    return total;
}

let numbers = 0;
let texts = 0;
let lists = 0;
let messages = 0;
for round in 10..50 {
    let a = spawn number(round);
    let b = spawn text(round);
    let c = spawn items(round);
    let d = spawn boom(round);
    // Made in place, as join_wait is next, then handed to other tasks.
    let p = spawn items(round);
    let first = join_wait(p);
    let q = spawn boom(round);
    let failed = join_wait(q);
    let ws: [join[int]] = [];
    for t in 0..8 {
        push(ws, spawn wait_number(a));
        push(ws, spawn wait_text(b, 200));
        push(ws, spawn wait_items(c, 200));
        push(ws, spawn wait_boom(d, 200));
        push(ws, spawn wait_items(p, 200));
        push(ws, spawn wait_boom(q, 200));
    }
    for i, w in ws {
        let got = join_wait(w) ?? -1000000;
        if i % 6 == 0 { numbers += got; }
        if i % 6 == 1 { texts += got; }
        if i % 6 == 2 { lists += got; }
        if i % 6 == 3 { messages += got; }
        if i % 6 == 4 { lists += got; }
        if i % 6 == 5 { messages += got; }
    }
}
println(numbers); // 8 waiters x (10 + ... + 49)
println(texts); // 40 x 8 x 200 x len("task 10")
println(lists); // 2 x 40 x 8 x 200 x len("a10" + "b10")
println(messages); // 2 x 40 x 8 x 200
