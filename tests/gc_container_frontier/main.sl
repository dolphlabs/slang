// Stores into lists and maps at every kind of position: appended, pushed
// where a pop made room, over an old element, and in a map whose deletes
// shift later entries down. Enough is allocated in between that an element
// whose count was not raised would be freed and reused. Every value must
// survive.
gc struct Item {
    name: str,
    n: int,
}

fn label(i: int) -> str {
    return "v" + to_str(i);
}

fn churn(n: int) -> int {
    let s = 0;
    let i = 0;
    while i < n {
        s = s + len(label(i));
        i = i + 1;
    }
    return s;
}

fn fail(msg: str) {
    println("FAIL " + msg);
    exit(1);
}

fn check_list(xs: [Item], what: str) {
    let i = 0;
    while i < len(xs) {
        let it = xs[i];
        if it.name != label(it.n) {
            fail(what + " at " + to_str(i));
        }
        i = i + 1;
    }
}

// Appends to a list, with a lot allocated in between.
fn appends() {
    let xs: [Item] = [];
    push(xs, Item { name: label(0), n: 0 });
    churn(20000);
    let i = 1;
    while i < 20000 {
        push(xs, Item { name: label(i), n: i });
        i = i + 1;
    }
    churn(20000);
    check_list(xs, "appends");
    println("appends");
}

// A push into the slot a pop left.
fn pop_then_push() {
    let xs: [Item] = [];
    let i = 0;
    while i < 1000 {
        push(xs, Item { name: label(i), n: i });
        i = i + 1;
    }
    churn(20000);
    let round = 0;
    while round < 200 {
        let k = 0;
        while k < 5 {
            let _p = pop(xs);
            k = k + 1;
        }
        k = 0;
        while k < 5 {
            let n = len(xs);
            push(xs, Item { name: label(n), n: n });
            k = k + 1;
        }
        churn(300);
        round = round + 1;
    }
    churn(20000);
    check_list(xs, "pop_then_push");
    println("pop_then_push");
}

// a[i] = v over an old element.
fn index_stores() {
    let xs: [Item] = [];
    let i = 0;
    while i < 2000 {
        push(xs, Item { name: label(i), n: i });
        i = i + 1;
    }
    churn(20000);
    let round = 0;
    while round < 400 {
        let at = (round * 37) % 2000;
        xs[at] = Item { name: label(at), n: at };
        churn(200);
        round = round + 1;
    }
    churn(20000);
    check_list(xs, "index_stores");
    println("index_stores");
}

// Maps: new keys (the append case), updates of existing keys, and
// deletes, whose shift of the order array moves later entries.
fn maps() {
    let m: map[str]Item = {};
    let i = 0;
    while i < 3000 {
        m[label(i)] = Item { name: label(i), n: i };
        i = i + 1;
    }
    churn(20000);
    // New keys, each followed by a delete earlier in the order array, which
    // shifts the new entry down.
    let next = 3000;
    let round = 0;
    while round < 300 {
        m[label(next)] = Item { name: label(next), n: next };
        next = next + 1;
        del(m, label(round * 3));
        churn(150);
        round = round + 1;
    }
    churn(20000);
    // Updates of keys that are still there.
    round = 0;
    while round < 300 {
        let u = round * 3 + 1;
        m[label(u)] = Item { name: label(u), n: u };
        churn(150);
        round = round + 1;
    }
    churn(20000);
    for k, v in m {
        if v.name != k || label(v.n) != k {
            fail("maps key " + k);
        }
    }
    if len(m) != 3000 {
        fail("maps size " + to_str(len(m)));
    }
    println("maps");
}

appends();
pop_then_push();
index_stores();
maps();
println("done");
