// A wire is a view of an arena's memory, freed when the function returns.
fn work(w: wire) { println(len(w)); }

fn start() {
    let a = arena_new(64);
    let w = a.wire(8);
    spawn work(w);
}

start();
