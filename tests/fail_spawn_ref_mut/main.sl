// As fail_spawn_ref; the write landed in whatever used the stack next and
// crashed the program.
fn work(n: int, p: &mut int) { *p = n; }

fn start() {
    let x = 7;
    spawn work(9, &mut x);
}

start();
