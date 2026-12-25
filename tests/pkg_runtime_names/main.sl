// Package functions whose names the runtime uses too. They shared its C
// prefix, so `trace.state` was the runtime's sl_trace_state (--mem-verify
// only) and `env.lock` its sl_env_lock (every build): neither compiled.
import "env";
import "task";
import "trace";

println(trace.state() + trace.alloc(1) + trace.free(2));
println(env.lock("a") + env.unlock("b") + env.copy("c"));
println(task.acquire(4) + task.cache(5));
let f = env.lock;
println(f("d"));

// The entry task's own C function is sl_main_task_entry.
fn task_entry() -> int { return 6; }
println(task_entry());

// A method's C name, sl_main_Point__m_x, is apart from a function's too.
gc struct Point { x: int }
impl Point {
    fn x(self: Point) -> int { return self.x; }
}
fn Point__m_x(p: Point) -> int { return p.x + 1; }
let p = Point { x: 1 };
println(p.x() + Point__m_x(p));
