// A task's result may hold no reference either: whoever waits for it could
// not know how long it is good for.
fn work() -> opt[&int] { return none; }

fn start() {
    let j = spawn work();
    let _r = join_wait(j);
}

start();
