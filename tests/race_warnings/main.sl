// What `slangc --warn-races` says, and what it must not say. run_tests.sh
// compares it with expected_warnings.txt. A line that ends in "// warns" is
// in there; nothing else may be. Nothing here runs: main only prints.

gc struct Store { items: map[str]int, names: [str], title: str, n: int, open: bool, lock: mutex }

// ---- a field used without the mutex it is written under ----

pub fn put(s: Store, k: str, v: int) {
    mutex_lock(s.lock);
    defer mutex_unlock(s.lock);
    s.items[k] = v;
    push(s.names, k);
    s.title = k;
    s.n = s.n + 1;
}

pub fn put_early(s: Store, k: str) -> bool {
    mutex_lock(s.lock);
    if has(s.items, k) {
        mutex_unlock(s.lock);
        return false;
    }
    s.items[k] = 0;
    s.n = s.n + 1;
    mutex_unlock(s.lock);
    return true;
}

pub fn size(s: Store) -> int {
    return len(s.items); // warns
}

pub fn title(s: Store) -> str {
    return s.title; // warns
}

pub fn drop_name(s: Store) {
    pop(s.names); // warns
}

pub fn after_unlock(s: Store) -> int {
    mutex_lock(s.lock);
    let n = s.n;
    mutex_unlock(s.lock);
    return n + len(s.names); // warns
}

pub fn one_branch(s: Store, lock_it: bool) -> int {
    if lock_it { mutex_lock(s.lock); }
    let n = len(s.items); // warns
    if lock_it { mutex_unlock(s.lock); }
    return n;
}

pub fn other_lock(s: Store, t: Store) -> int {
    mutex_lock(t.lock);
    let n = len(s.items); // warns
    mutex_unlock(t.lock);
    return n;
}

pub fn bump(s: Store) {
    s.n = s.n + 1; // warns
}

pub fn no_reason(s: Store) -> int {
    return len(s.items); // unguarded:
}

// a number may be read, and a comment says that a use is meant
pub fn count(s: Store) -> int { return s.n; }
pub fn excused(s: Store) -> int {
    return len(s.items); // unguarded: only the debug page shows it
}

// the caller holds it
fn clear_locked(s: Store) {
    s.items = {};
    s.names = [];
}
pub fn reset(s: Store) {
    mutex_lock(s.lock);
    clear_locked(s);
    mutex_unlock(s.lock);
}
pub fn reset_named(s: Store) {
    let m = s.lock;
    mutex_lock(m);
    clear_locked(s);
    mutex_unlock(m);
}

// taken, and given up, in another function
fn take(s: Store) { mutex_lock(s.lock); }
fn give(s: Store) { mutex_unlock(s.lock); }
pub fn through_helpers(s: Store) -> int {
    take(s);
    let n = len(s.items);
    give(s);
    return n;
}

pub fn try_it(s: Store) -> int {
    if !mutex_trylock(s.lock) { return 0; }
    let n = len(s.items);
    mutex_unlock(s.lock);
    return n;
}

pub fn in_select(s: Store, c: chan[int]) -> int {
    let n = 0;
    mutex_lock(s.lock);
    select {
        case let _v = chan_recv(c) { n = len(s.items); }
        default { n = len(s.names); }
    }
    mutex_unlock(s.lock);
    return n;
}

// nobody else has it yet
fn fill(s: Store) { s.title = "new"; }
pub fn make(fail: bool) -> result[Store, str] {
    if fail { return err("no"); }
    let s = Store { items: {}, names: [], title: "", n: 0, open: true, lock: make_mutex() };
    s.items["a"] = 1;
    fill(s);
    return ok(s);
}
pub fn make_two() -> result[Store, str] {
    let r = make(false);
    guard let s = r else let e = err_of(r) { return err(e); }
    s.title = "two";
    return ok(s);
}

// two mutexes: which one it belongs to is not known
gc struct Pair { a: mutex, b: mutex, xs: [int] }
pub fn pair_put(p: Pair) { mutex_lock(p.a); push(p.xs, 1); mutex_unlock(p.a); }
pub fn pair_len(p: Pair) -> int { return len(p.xs); }

// one task uses it at a time; the mutex is for closing it
gc struct Conn { seq: int, fd: int, lock: mutex }
pub fn conn_close(c: Conn) { mutex_lock(c.lock); c.seq = c.fd; mutex_unlock(c.lock); }
pub fn conn_send(c: Conn) { c.seq = c.seq + 1; }

// ---- a value that several tasks have, with no mutex ----

gc struct Counter { n: int, log: [str], stop: bool }

fn add(m: map[int]int, k: int, done: chan[int]) { m[k] = k; chan_send(done, 1); }
fn note(c: Counter) { push(c.log, "x"); }
fn note_deep(c: Counter, done: chan[int]) { note(c); chan_send(done, 1); }
fn fill_one(xs: [int], i: int, done: chan[int]) { xs[i] = i; chan_send(done, 1); }
fn stopper(c: Counter) { c.stop = true; }
fn show(c: Counter) { println(len(c.log)); }
fn show_n(m: map[int]int) { println(len(m)); }
fn safe_put(s: Store) { put(s, "k", 1); }

pub fn in_a_loop(done: chan[int]) {
    let m: map[int]int = {};
    for i in 0..4 {
        spawn add(m, i, done); // warns
    }
}

pub fn two_spawns(c: Counter, done: chan[int]) {
    spawn note_deep(c, done);
    spawn show(c); // warns
}

pub fn and_the_spawner(done: chan[int]) {
    let m: map[int]int = {};
    spawn add(m, 1, done);
    println(len(m)); // warns
    chan_recv(done);
}

pub fn spawner_writes(m: map[int]int) {
    spawn show_n(m);
    m[1] = 2; // warns
}

pub fn waits_first(done: chan[int]) {
    let m: map[int]int = {};
    spawn add(m, 1, done);
    chan_recv(done);
    println(len(m));
}

pub fn one_at_a_time(done: chan[int]) {
    let m: map[int]int = {};
    for i in 0..4 {
        spawn add(m, i, done);
        chan_recv(done);
    }
}

pub fn a_new_one_each(done: chan[int]) {
    for i in 0..4 {
        let m: map[int]int = {};
        spawn add(m, i, done);
    }
}

pub fn own_elements(xs: [int], done: chan[int]) {
    for i in 0..len(xs) { spawn fill_one(xs, i, done); }
}

pub fn a_flag(c: Counter) {
    spawn stopper(c);
    spawn stopper(c);
}

pub fn locked_inside(s: Store) {
    spawn safe_put(s);
    spawn safe_put(s);
}

println("ok");
