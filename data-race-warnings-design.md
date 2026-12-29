# Data race warnings

Status: accepted, 2026-12-29. Step 1 of [the order](#how-we-know-it-is-good-enough)
is built: `src/codegen/race.c`, behind `--warn-races`.

The compiler should warn when two tasks can use the same value and nothing
keeps them apart. Today it says nothing, and the README tells you to be
careful.

## What goes wrong today

Each program was run six times on an Apple Silicon Mac, with eight tasks
sharing one value and no lock.

| shared value | result |
|---|---|
| `map`, each task adds its own keys | crashed 6 of 6 |
| `[int]`, each task pushes | crashed 5 of 6, lost items in the other |
| an `int` field, each task adds 1 | wrong total 4 of 6 |

A race on a map, a list or a `str` field is a memory error, because the old
value is freed while another task reads it. A race on a number gives a wrong
number.

`--race` finds these, but only if you think to use it and the race happens in
that run.

It is not only a beginner's mistake. `httpc.set_proxy` changes `c.proxy_url`
under the client's lock, and `resolve_proxy` reads it without the lock. Changing
the proxy while requests run is a use-after-free: 3 of 3 runs under `--asan`.

## What to warn about

Two rules. Both only look at code the compiler can see, and both say nothing
when unsure.

### Rule 1: used without its lock

Slang code mostly guards shared data with a `mutex` field in the same
`gc struct`. The standard library, the demo and the other slang repos have
about 100 such structs.

If a field is written somewhere while `x.lock` is held, it belongs to that
lock. The compiler then warns about:

- a write to it without the lock
- a read of it without the lock, if it is a `str`, `bytes`, list, map or
  `gc struct`

```
store.sl:9: warning: 'items' is read without 'lock', which guards it at store.sl:6; another task may be changing it
```

It does not warn when:

- the object was made in this function and no other task has it yet
- every caller already holds the lock (the usual "caller holds the lock" helper)
- the read is of a number or a `bool`. `if c.closed` before taking the lock is
  common, and it cannot corrupt memory
- the struct has two mutexes, so which one guards the field is not known
- it is a number or a `bool`, and it is written without the lock more than
  half as often as with it. A connection that one task uses at a time looks
  like that: its lock is there to close it
- the function started the tasks itself and has waited since

### Rule 2: shared with no lock at all

A list, map or `gc struct` goes to a task that changes it with no mutex held,
and one of these is also true:

- the same value goes to another task, such as by a `spawn` in a loop
- the function that spawned the task uses the value again before it waits for
  anything (`join_wait`, `chan_recv`, `select`)

```
main.sl:7: warning: 'm' goes to several tasks, and 'add' changes it at main.sl:2 without a lock
```

It says nothing about a store to a list's element, since tasks often fill one
part each, or about setting a flag to a constant.

This catches all three programs in the table. Rule 1 catches `set_proxy`.

## What it will not catch

- a value shared through a channel, a function value or a field of another
  object
- two tasks that hold different locks
- a wrong order of otherwise locked steps

So no warning does not mean no race. `--race` stays the tool for checking a
program, and the README has to say so.

## How it works

The borrow checker's control-flow form (`mir.c`) already has what this needs:
every branch and early return, and deferred calls where they run. That puts
`defer mutex_unlock(..)` in the right place without extra work.

1. For each function, find which locks are held at each point. A lock counts
   as held only if it is held on every path there.
2. For each parameter, note whether the function changes it with no lock held,
   directly or through what it calls. Repeat until nothing changes, as
   `compute_quiet_fns` does.
3. Apply the two rules.

It only reads the program: the C that is generated stays the same.

## How we know it is good enough

A warning that is often wrong gets ignored. I tried rule 1 as a rough text
scan. It flagged 70 fields, and most of those I read were wrong, because the
scan lost track of the lock at early returns. The control-flow form fixes that
kind of mistake. One kind stays: a connection taken from a pool belongs to one
task at a time, so it is used without a lock on purpose.

So it is built in this order:

1. The pass, behind a flag and off by default. Run it on the standard library,
   the tests and the other repos, and read every warning it gives.
2. Turn it on by default only if at least 9 in 10 are real problems. If not,
   narrow the rules first, or leave it behind the flag.
3. Fix what it finds in the standard library, and make CI fail on new ones.

### What step 1 found

Every package of the standard library, its tests and benchmarks (442
programs), and 77 programs of the other slang repos gave 23 warnings. I read
each one:

| | warnings |
|---|---:|
| a race, on a `str`, map or other object | 14 |
| a race on a number or a value set once at the start, with little effect | 6 |
| a race that a test makes on purpose | 1 |
| wrong | 2 |

- Real: `httpc` proxy settings; `pg.parameter` and three reads of a
  connection's last error; `pg` making a TLS context twice; `kafka`'s pending
  error and transaction error; `mongo` changing a pool's settings as it
  connects.
- Little effect: a logger's channel that `start` sets once (4), the size that
  `Hub.add` returns (both `zokor`), and a stream number in `http3`.
- Wrong, both in `zokor`: a socket's close reason, read after receiving the
  message that was sent once it was set, and its end reason, read once
  nothing can change it any more.
- Only the `httpc` one was made to fail. The others were judged by reading.

So 21 of 23 are races, and 14 of 23 are ones worth fixing for their own sake.
Whether that meets step 2 is still to be decided.

The pass adds 1.6% to building the largest program (0.2 s of 12.4 s).

**Done when:** the programs above and the old `httpc` each give a warning; the
standard library gives none; the bar in step 2 is met; and compiling the
largest program takes at most 2% longer.

## Decided

1. **It is a warning, not an error.** The compiler cannot be sure, and an error
   would stop programs that work.
2. **A comment on the line, `// unguarded: <why>`, silences it**, so the reason
   stays in the code.
3. **The program and its packages are checked**, but not the standard library,
   which the user cannot change. CI checks that.
