# Concurrency

> M:N green threads, channels, select and mutex.

## Concurrency

`spawn` submits a function as an `sl_task` on the M:N worker pool;
`chan[T]` is a bounded, park-aware queue. The pool has one worker per
CPU the process may run on: the online CPUs, narrowed on Linux by the
affinity mask (`taskset`, a container cpuset) and by a cgroup CPU quota
(`docker --cpus`, a Kubernetes CPU limit), rounded up and at least 2.
`SLANG_WORKERS=N` overrides it.
Blocking-looking code stays blocking-looking — `net.accept`,
`net.recv`, `time.sleep`, `io.read_line`, and `chan_send`/`chan_recv` park the task
and return the OS thread to the pool. There is no colored-function
split. TLS handshake and I/O park on the same reactor as TCP
  (`SSL_ERROR_WANT_READ`/`WANT_WRITE`). DNS (`getaddrinfo`) runs on
  a dedicated thread; the dialing task parks until it finishes.

```slang
fn worker(id: i32, results: chan[i32]) {
    chan_send(results, (id * 10) as i32);
}

let results: chan[i32] = make_chan(3);
spawn worker(1, results);
spawn worker(2, results);
spawn worker(3, results);

let mut_sum = 0;
for i in 0..3 {
    let v = chan_recv(results);       // blocks until a value or close
    guard let x = v else {
        println("channel closed early");
        exit(1);
    }
    mut_sum = mut_sum + x;
}
println(mut_sum); // 60

chan_close(results);
chan_recv(results) ?? -1;  // none after close+drain -> -1
```

- **`spawn f(args...);`** evaluates every argument in the spawning
  context (no closures — nothing is captured implicitly) and submits
  `f` as a growable-stack task on the striped run queues (16 hashed
  stripes, plus a global doorbell for sleepers). Every worker scans the
  stripes from a starting point that moves on each pop, so every stripe
  is served at the same rate and no runnable task waits indefinitely.
  A task woken or spawned by a running task goes to that worker's
  `runnext` slot instead and runs there next, while the caches are warm
  (a request handed to a child task and back, a channel's two ends); a
  chain of such hand-offs shares one time slice, and an idle worker
  steals a slot rather than sleep. A worker that runs out of work spins
  for up to 20 µs first, watching the stripes and (on Linux) the
  network without blocking, and up to half the workers spin at once; a
  queued task wakes at most one sleeping worker, and none while one
  spins. A spawn whose task's very next step
  is `join_wait` on it (`let h = spawn f(); let r = join_wait(h);`, or
  `join_wait(spawn f())`) wakes no idle worker at all: the spawner parks
  at once and its own worker runs the child, then the spawner again.
  A task that runs past its time slice without reaching a yield point is
  preempted asynchronously: a signal redirects it into a trampoline that
  saves every register, parks it, and restores them all when it resumes.
  `SLANG_SCHED_STAT=1` prints scheduler counts at exit, among them
  `async_preempts` and `misaligned_preempts`, the preemptions whose
  trampoline called C on a stack off the ABI's 16-byte alignment (always
  0; `tests/run_tests.sh` checks it), and `deadline_waits` and
  `reactor_nudges`: IO waits that carried a deadline, and those that had
  to wake the reactor to recompute its sleep, and `runnext_wakes`, the
  sleeping workers woken for a task put in a runnext slot, and
  `idle_wakes`, every time a sleeping worker woke, and
  `park_lock_waits`, the parks and resumes that waited for the parked
  registry's lock. The reactor never sleeps
  more than a second, so only a deadline closer than that nudges it.
  `f` may be a plain top-level function, an `extern fn`, or a
  **function value** (`spawn w(1, out);`, `spawn job.run(x);`) — not a
  method and not a builtin. There is no `spawn` on `net.*`/`time.*`
  calls directly; wrap the native call in a plain function and spawn
  that instead.
  As a statement, the result is discarded. As an expression,
  `let h = spawn f(...)` has type `join[T]` when `f` returns `T`.
  `join_wait(h) -> result[T, str]` parks until `f` finishes; a panic
  in that task is `err`, not process death. Any number of tasks can wait on
  the same join: each is woken and gets the same result.
- **`chan[T]`**, built with `make_chan(capacity)` (element type
  inferred from an annotated binding, same as `none`): `chan_send(ch,
  v)` blocks while full, `chan_recv(ch) -> opt[T]` blocks while empty
  and returns `none` once the channel is closed and drained (instead
  of inventing a second return-value convention, it reuses `opt[T]`),
  `chan_close(ch)` wakes every blocked sender/receiver. Sending on a
  closed channel is a checked runtime error, not undefined behavior.
- **`select`** waits on several channels (or timeouts) at once and runs
  the arm that becomes ready first:

  ```slang
  while work_open || quit_open {
      select {
          case let job = chan_recv(work) when work_open {
              if let j = job {
                  handle(j);
              } else {
                  work_open = false;
              }
          }
          case let q = chan_recv(quit) when quit_open {
              quit_open = false;
          }
          case after(100000000) {
              // optional relative timeout in nanoseconds
          }
      }
  }
  ```

  A `case let v = chan_recv(ch)` arm binds `v` to `opt[T]` for that
  arm's body, exactly as a plain `chan_recv` would — `none` means the
  channel is closed and drained. A `case chan_send(ch, v)` arm is ready
  when the channel has buffer space and binds nothing. Sending on a
  closed channel from a send arm is the same checked runtime error as
  `chan_send` itself.

  A `case after(ns)` arm accepts an integer or duration in nanoseconds
  (`<= 0` fires immediately), and `case until(deadline)` accepts an
  `until` deadline (`until_never()` leaves the arm disabled). Neither
  timeout arm takes a `let` binding.

  Any `case` arm may end with an optional `when <bool>` guard before
  `{`: when the guard evaluates to `false`, the arm is skipped without
  evaluating its channel, send value, or timeout expression. If every arm
  is disabled (by `when false` or `until(until_never())`), `select` runs
  `default` if present, or fails at runtime if there is no `default`.

  Every enabled arm's expressions are evaluated **once**, before the
  select blocks. With no `default` and at least one enabled arm that
  never becomes ready, `select` parks forever — the same as `chan_recv`
  on a channel nobody sends to. Which arm wins when several are ready is
  not specified: polling starts at a rotating offset, so a busy first
  channel cannot starve the later arms.

  **A closed channel is permanently ready.** Its recv arm fires
  immediately and forever with `none`. In a multi-channel loop, gate off
  closed channels with `when` (as shown above and in
  `tests/select_timeout/main.sl`), or use the close as the loop exit
  condition as `tests/select/main.sl` does.

- **`mutex`**, built with `make_mutex()`: `mutex_lock(m)` /
  `mutex_unlock(m)` around whatever the lock protects, and
  `mutex_trylock(m) -> bool` when you would rather do something else
  than wait. A contended lock parks the *task*, not the worker thread,
  so a handler waiting its turn costs a queue slot rather than one of
  the pool's OS threads — the same reason `chan` parks. A `mutex` is a
  handle: copying the binding aliases the same lock.

  Two things are checked rather than left to chance, because both
  otherwise present as something other than what they are:

  - Locking a mutex this task already holds is a runtime error.
    slang's mutexes are **not** recursive, and without the check the
    task would park forever on itself — a hang is the least useful
    diagnosis available.
  - Unlocking a mutex this task does not hold is a runtime error. The
    alternative is corruption in whatever the lock was protecting,
    discovered much later and somewhere else.

  Use `defer mutex_unlock(st.lock);` inside a function so every
  exit path — including early returns — releases the lock in LIFO
  order after evaluating the return expression:

  ```slang
  gc struct State { tasks: [Task], next_id: int, lock: mutex }

  fn create(st: State, title: str) -> Task {
      mutex_lock(st.lock);
      defer mutex_unlock(st.lock);
      let t = Task { id: st.next_id, title: title, done: false };
      st.next_id = st.next_id + 1;
      push(st.tasks, t);
      return t;                 // t is evaluated, then mutex_unlock runs
  }
  ```

  A mutex is not always the right tool. `demo/samplex/server.sl` uses
  one because many handlers touch one list. `stdlib/http2/conn.sl`
  deliberately does not: its single writer task also guarantees that a
  HEADERS block and its CONTINUATION frames are never split by another
  frame, which a lock would not give.
- **Failure isolation**: a runtime error (an out-of-bounds index, a
  missing map key, integer division by zero, ...) inside a spawned
  task ends *that task* — printed to stderr as `task panicked: ...` —
  not the whole process. The same error in the main task still ends
  the process, same as today; there is no isolation boundary around
  top-level code. `exit(code)` always ends the whole process
  regardless of which task calls it — it means what it always means.

**References stay in one task.** A `&T`, a `&mut T` or a `wire`, or anything
that holds one, cannot be an argument or the result of a spawned function, or
go through a channel: the other task may still be using it after what it
points to is gone. The compiler refuses it. Pass the value itself, or a
`gc struct`, which every task that has it keeps alive.

**What this does not give you.** The borrow checker covers references
inside one task; it does not look at what tasks share.
slang's answer to "many tasks, no data races" is thread
isolation plus channels for the values that need to move between
tasks, not a type system that forbids sharing mutable state. Passing
a struct, list, or map into a spawned task and mutating it from more
than one task concurrently is exactly as unsafe as it is in Go or
Java: nothing currently stops you, so don't — `mutex` is there when
you need it, and `--warn-races` points out the common mistakes. `join_wait` waits for one spawned task.
`proc.active_tasks()` (see the `proc` section) is the aggregate count
of everything currently in flight,
useful for draining on shutdown but not for waiting on one task in
particular.

---

slang is built and maintained by **Dolphlabs** (Dolph Tech Limited) — https://dolphlabs.com
