// A context made for a request, handed to a task, and never cancelled or
// released: it and its parent point at each other, so both leak until the
// shared collector exists (shared-cycles-design.md).

import "context";

fn work(c: context.Context) -> int {
    if context.is_done(c) { return 1; }
    return 0;
}

fn request() -> int {
    let c = context.with_cancel(context.background());
    let h = spawn work(c);
    return join_wait(h) ?? 0;
}

let n = 0;
for i in 0..500 {
    n += request();
}
println(n);
