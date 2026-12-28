// Leaf-loop poll: a tight while loop over a live list must produce the
// right answer, keep the list alive, and still check in with the scheduler
// (the poll's slow path) while other work allocates.
fn sum(t: [int]) -> int {
    let total = 0;
    let i = 0;
    while i < len(t) {
        total = total + t[i];
        i = i + 1;
    }
    return total;
}
fn range_sum(n: int, t: [int]) -> int {
    let total = 0;
    for i in 0..n {
        total = total + t[i];
    }
    return total;
}
let t: [int] = [1, 2, 3, 4, 5];
println(to_str(sum(t)));
println(to_str(range_sum(len(t), t)));
