// The reference is inside a struct, inside a list.
struct Holder<'a> { r: &'a int }
fn work(hs: [Holder]) { println(*hs[0].r); }

fn start() {
    let x = 7;
    spawn work([Holder { r: &x }]);
}

start();
