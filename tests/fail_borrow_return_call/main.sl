// A local's reference must not get out through a call either.
fn same(x: &int) -> &int { return x; }
fn bad() -> &int {
    let n = 1;
    return same(&n);
}

println(*bad());
