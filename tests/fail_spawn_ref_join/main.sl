// Refused even as an expression whose join is waited for: the join can also
// be returned, or never waited on.
fn work(p: &int) -> int { return *p; }

fn start() -> join[int] {
    let x = 7;
    return spawn work(&x);
}

println(join_wait(start()) ?? -1);
