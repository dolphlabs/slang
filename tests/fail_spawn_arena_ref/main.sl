// A reference into an arena, which is freed when the function returns.
fn work(p: &int) { println(*p); }

fn start() {
    let a = arena_new(64);
    let r = a.alloc(7);
    spawn work(r);
}

start();
