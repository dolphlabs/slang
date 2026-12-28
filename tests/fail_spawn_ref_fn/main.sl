// Through a function value.
fn work(p: &int) { println(*p); }

fn start() {
    let f: fn(&int) = work;
    let x = 7;
    spawn f(&x);
}

start();
