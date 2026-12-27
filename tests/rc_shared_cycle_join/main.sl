// A cycle through a finished task's result: a job that keeps the join of
// the task that returned it. A join is shared from the start, so this
// leaks until the shared collector exists (shared-cycles-design.md).

gc struct Job {
    id: int,
    task: opt[join[Job]],
}

fn work(j: Job) -> Job {
    return j;
}

fn start(i: int) -> int {
    let j = Job { id: i, task: none };
    j.task = some(spawn work(j));
    return j.id;
}

let sum = 0;
for i in 0..500 {
    sum += start(i);
}
println(sum);
