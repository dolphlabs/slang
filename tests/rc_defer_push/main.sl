// `defer push(xs, v)` gives xs back, which is not a new reference. It was
// released as one, freeing the caller's list after two calls.
fn log(xs: [int], n: int) { defer push(xs, n); xs[0] = xs[0] + 1; }
fn names(xs: [str], n: int) { defer push(xs, "name-" + to_str(n)); }
fn fresh(n: int) -> int { defer push([n], n + 1); return n; }
fn boom(xs: [int]) -> int { defer push(xs, 99); panic("boom");  return 0; }

let xs = [0];
let ss: [str] = [];
for i in 1..6 { log(xs, i * 10); names(ss, i); }
println(inspect(xs));
println(inspect(ss));
println(fresh(7));
let j = spawn boom(xs);
join_wait(j);
println(inspect(xs));
