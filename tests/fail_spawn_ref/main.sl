// A reference to a local given to a task, which may still be running when
// the function has returned and its stack is something else's. This compiled
// and printed garbage.
fn work(p: &int) { println(*p); }

fn start() {
    let x = 7;
    spawn work(&x);
}

start();
