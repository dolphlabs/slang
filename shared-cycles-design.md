# Freeing cycles that tasks share

Status: accepted. Nothing here is built yet. This is item 5 of
[mem-roadmap.md](mem-roadmap.md).

## The problem

slang frees an object when its reference count reaches zero. Two objects that
point at each other never reach zero, so a cycle collector (`runtime/sl_orc.c`)
looks for them. It works on one task's objects and skips every object marked
shared, that is, one that has been handed to another task.

**A cycle that has been shared is never freed.** An object stays marked shared
for life, even when one task is left using it.

Measured with slangc 0.4.5 on macOS arm64, under `--mem-verify`:

| Program | Left at exit |
|---|---|
| 1,000 pairs that point at each other, in one task | 0 |
| The same pairs, each passed to a `spawn` | 2,000 objects, 96 KB |
| 1,000 `context.with_cancel`, passed to a `spawn`, never cancelled | 9,000 blocks, 800 KB |
| 1,000 `gc struct`s, each sent to a channel it holds | 3,000 blocks, 272 KB |
| 1,000 plain structs, each sent to its own reply channel | 2,000 blocks, 288 KB |
| 1,000 jobs, each keeping the `join` of a task that returned it | 3,000 blocks, 272 KB |
| `stdlib/pool`, 8 tasks on 2 connections, 104,000 rounds | 0 |

- The `context` row matters most: contexts are made per request, and one
  forgotten `cancel` costs about 800 bytes for good. Its docs do say to call
  `cancel` or `release`.
- The channel rows leak without any other task taking part: a channel is
  created shared, and sending a value marks it shared.
- The pool does not leak. The roadmap gave it as the example, but `Pool`,
  `Waiter` and `Lease` do not point back at each other.
- Standard library packages with types that can form a cycle include
  `context`, `http2`, `httpc`, `nats`, `redis`, `s3`, `trace` and `xml`. They
  break their cycles by hand today.

## Goal

Free shared cycles, including those through a channel's queue or a `join`'s
result, **without stopping the program**, at no cost to programs that share no
cyclic types.

Not a goal: making unsynchronised use of one object by two tasks safe. That
stays a data race in the program.

## The idea

Garbage cannot change. If no task can reach a group of objects, no task can
modify it either. So the collector may work out its answer while everything
runs, as long as it can tell afterwards that the answer still holds.

It needs to know one thing about each object: *has anyone dropped a reference
to this since I looked?* One bit in the count, the **mark**, answers that. The
collector sets it, and every release clears it in the same atomic step that
lowers the count.

## The algorithm

One collection runs at a time, on a thread of its own (`runtime/sl_scc.c`). A
program whose tasks never pause still gets collected, and a long walk takes no
worker away from them.

1. **Suspects.** When a release leaves a shared object of a cyclic type above
   zero, the object goes on the suspect list, once. This is the only event
   that can turn a cycle into garbage.
2. **Take.** For each suspect whose count is not zero, add one reference of
   the collector's own and set the mark, in one atomic step.
3. **Walk.** For each object taken, copy out the references it holds, under
   its guard (below). Take each object found that is not taken yet, still
   under the guard. Note every edge from one object to another. A struct or a
   `join` is copied in one go. A list, map or channel queue is copied 4,096
   slots at a time, letting go of the guard in between.
4. **Read the counts.** After the last copy, read each object's count once.
   It has an outside reference if the mark is gone, or if the count is not
   exactly `1 + edges found into it`.
5. **Spread.** Everything reachable from an object with an outside reference
   is live. The rest is garbage.
6. **Free the garbage** as `sl_orc_collect` does today: make its counts inert,
   run each drop, free the blocks.
7. **Let go of the live ones:** drop the collector's reference. If that was
   the last one, destroy the object normally.

### Why it is safe

Let T be the moment the last copy in step 3 ends. Take an object x judged
garbage.

- Its mark was still set when its count was read, after T. So since x was
  taken, nothing released a reference to it.
- Every edge into x was seen after x was taken, or as x was taken. An edge
  goes away when x is released, or when it is moved out of its slot, and both
  clear x's mark. So at T all those edges are still there.
- No edge was counted twice. That could only happen in a container copied in
  slices, if an element moved to a later slot. Such a move clears the
  container's own mark, so the container is live, and with it all it holds.
- Its count was exactly those edges plus the collector's own. With no
  releases, a new reference could only have raised it. So at T there were no
  others.

This holds at T for every object in the group at once. At T, then, every
reference to the group comes from inside it or from the collector. No task can
reach it, so none ever will.

Borrows are covered. Reading a field takes no reference, but the task that
does it holds a counted reference to something the walk started from, or
passed through. That object shows an outside reference, or lost its mark.

So three things clear a mark, and all three are needed:

| Event | Whose mark |
|---|---|
| A release | the object released |
| A reference moved out of a slot with no release: `pop`, a channel receive, a map delete | the object moved |
| Elements moving between slots: insert, remove, sort, a map rebuild, a queue's receive | the container |

### Why nothing is missed

A cycle becomes garbage when the last outside reference to it is dropped. That
is a release that leaves the count above zero, so its object becomes a suspect.
Taking a suspect off the list happens before its count is read, so a release
during a collection puts it back on the list for the next one.

## What changes in the runtime

### The count word

For a shared object of a cyclic type, `sl_hdr.rc` is split:

| Bits | Meaning |
|---|---|
| 0–28 | the count, up to 536 million |
| 29 | destroyed: children dropped, block not yet freed |
| 30 | on the suspect list |
| 31 | the mark |

- `sl_retain` stays one atomic add.
- `sl_release` becomes a compare-and-swap that lowers the count and clears the
  mark. It has to be one step: with two, a task preempted between them hides a
  release from the collector.
- An object that reaches zero while on the suspect list is destroyed at once,
  as now. Only its block waits, for the collector to take it off the list.

Every other object keeps the code it has.

### The guard

The collector must not copy an object's references while a task is writing
them. Three things would go wrong: an enum's tag and payload change
separately, `push` can move a list's storage and free the old one, and a
reference read from a slot can be released before the collector counts it.

So a store takes a short lock around *read the old value, write the new one*,
and the collector takes the same lock around each copy.

- Locks are a fixed table indexed by the address's memory page. A store
  through a `&mut` knows the address of its slot and not the object it is in,
  which rules out a lock in the object.
- A store locks one entry: that of the slot, or of the list or map header. The
  collector locks every entry covering the object, in order.
- Nothing is allocated, released or waited for inside. The old value is
  released after unlocking. Preemption is off while the lock is held.
- The collector copies at most 4,096 slots before letting go, which bounds how
  long a store can be held up. For each slice it reads the container's storage
  and length afresh, since `push` may have moved them. If the container's mark
  is gone, it stops copying: the container is live.

A store takes the guard only if **both** hold:

- its type can be part of a cycle, which slangc knows when compiling, and
- the object is shared, or cannot be shown to be on the task's own stack.
  Stores already make this test, to decide whether to share the new value.

In code generation this is one helper in `src/codegen/move.c`,
`rc_slot_store`. It replaces the "release old, write new" lines in `stmt.c`.
In `sl_containers.c` it covers `push`, `pop`, `sl_map_put` and `sl_map_del`. A
lint in `run_tests.sh` fails if a store of a cyclic type is
emitted anywhere else, as it does for the share barrier.

### Channels and joins

Neither has a `visit` function today, so no collector sees what they hold.

- **A channel** gets one that goes over its queue from `head`, for `count`
  values. Its guard is the lock it already has, `c->mu`, which every send and
  receive takes. Sends and receives gain no new lock.
- **A receive** moves the value out with no release, so it clears two marks:
  the value's and the channel's. Only for a channel that can be in a cycle.
- **A `join`** gets one that covers its result once the task has finished, under
  the join's own lock. The result is written once and never moves.
- **Tasks waiting on a channel or `join`** are outside references. They hold
  it on their stacks, so nothing a parked task uses is ever freed. A task
  parked for good still keeps what it holds: that is a stuck task, not a cycle.
- **A value being sent** while the queue is full is still the sender's. It
  counts as an outside reference until it is in the queue.

A cycle through either is always made of shared objects, because a channel and
a `join` are created shared and mark what is put in them. So the per-task
collector needs no change for this. (The `join` of a spawn that runs in place
is not shared, but it never leaves the statement that waits on it.)

`compute_struct_cycles` in `src/codegen/program.c` does not look through
`chan[T]` or `join[T]`, and only asks whether a *gc struct* can reach itself.
It must also ask that of containers: `struct Req { reply: chan[Req] }` has a
cycle with no gc struct in it. The answer is kept apart from `SL_HDR_CYCLIC`,
in a header flag of its own. Otherwise a type that is only cyclic through a
channel would cost the per-task collector work for cycles it can never find.

### When it runs

- After 256 suspects at first. The trigger then moves up or down with how much
  each collection freed, as the per-task collector's does.
- Most suspects die moments after they become one, and their blocks wait on the
  list. So when the trigger is reached, those are freed first, and a collection
  runs only if half the trigger is still alive. That keeps the trigger, and the
  memory waiting, within a few times the number of live objects. Without it, an
  HTTP/2 server grew by about 150 bytes a request.
- Once more at exit under `--mem-verify`, before live blocks are counted, and
  in `<name>_stop` for a library.
- A walk has no size limit. A walk that finds mostly live objects raises the
  trigger by half, so a large live graph is not walked over and over.

While a collection runs it holds a reference to each object it walks. If the
program drops the last other one meanwhile, that object is destroyed when the
collection ends, on the collector's thread, and not at the release.

## What it costs

| Event | Today | After |
|---|---|---|
| A program with no type that can be in a cycle | – | no change: the checks are compiled out |
| Anything on an object that is not shared | – | no change |
| Retain and release of a shared, acyclic object | 13.4 ns | no change |
| The same, shared and cyclic, one task | 13.4 ns | 13.3 ns |
| The same, 8 tasks on one object | 864 ns | 1,182 ns |
| A store into a shared object of a cyclic type | 7.9 ns | 13.9 ns |

Measured on an Apple silicon Mac. The store row is a slang program, built with
step 2 and without it. The retain and release rows are small C programs. The
8-task row is the worst case: every task hits one count without pause.

`bench/http/realserver`, a JSON round trip, channel sends and receives, and
lists and maps came out level with step 2, within 1% or so. None of those
programs has a cyclic type.

## Checked so far

A simulation of the algorithm compares each answer with what is really
reachable. Three tasks load, store, move, pop, insert, swap, send and drop
references to structs, lists and queues, in random order with the collector.
Some work is done through borrowed references, and lists and queues are copied
one slot at a time.

| Version | Runs | Freed something in use |
|---|---|---|
| As above | 113,422 | 0 |
| A release leaves the mark set | 38,473 | 226 |
| Elements moving between slots leave the container's mark set | 38,027 | 42 |
| Moving a reference out leaves its mark set | 38,155 | 1 |

In the first row all 1.2 million objects in garbage cycles were freed, about
317,000 of them queues, with none left behind. The other rows show that the
check can find a mistake, and that no rule can be dropped.

It does **not** cover the guard, the suspect list, memory ordering between
cores or slang's own code. Those are what the tests below are for.

### The stress test

`tests/soak.sh` on GitHub's 4-core Linux runners, 10 minutes each, collecting
on every suspect, on every 20, and at the normal trigger in turn. No report
and no wrong value:

| | x86_64 | arm64 |
|---|---|---|
| Runs under ASan | 264 | 360 |
| Runs under the race detector | 81 | 81 |

### Pauses

`bench/gc/shared_pause`: a 5 ms timer while 100,000 shared objects are
collected without a break, 20 runs of 1,000 ticks each. "Busy" has the
collector off and one ordinary task keeping a core busy.

| Ticks over 1 ms late, of 20,000 (worst) | Collector off | Busy | Collector on |
|---|---|---|---|
| x86_64 | 60 (3.1 ms) | 30 (3.1 ms) | 3 (2.2 ms) |
| arm64 | 2 (1.3 ms) | 14 (3.3 ms) | 21 (2.9 ms) |

The runners are shared machines, and x86_64 was noisy in this run. In two
earlier ones it had 2 to 6 late ticks with the collector off and 11 to 12 with
it on. So a collection that never ends makes a few ticks in 10,000 late, about
as a busy task does. The collector takes a core; it does not stop the others.

## Alternatives

- **Pause all tasks and scan.** Much simpler, with no guard and no mark. But
  every request waits for the scan, and the wait grows with the number of
  shared objects. This is the fallback if the guard proves too costly.
- **Delay freeing instead of guarding stores.** Not enough here: a list's
  storage and an enum's payload change in place, so a delayed free would still
  let the collector read a number as a pointer.
- **Weak references.** The programmer marks the back-pointer. Cheap and exact,
  but new syntax, and one forgotten mark leaks again.

## Left out

- **Cycles through C memory** (`c.hold`). A held value counts as an outside
  reference, so it is safe and stays alive.

## Steps

Each is a pull request of its own.

- [x] **0. Fix the per-task collector's lists.** A bug found while writing
  this, and there today without any sharing. A cycle whose last outside
  reference is to a *list* in it is missed if a collection ran while that list
  was held: only structs become suspects. Holding `a.kids` leaks where holding
  `a` does not. Lists and maps that can be in a cycle get `SL_HDR_CYCLIC`,
  which the shared collector needs too.
- [x] **1. Tests that fail today:** shared pairs, a `context` that is never
  cancelled, a parent and child list, a map, and an enum field, each with a
  steady live count over many rounds. The same for a queue holding its own
  channel, a reply channel in a plain struct, and a job holding its own `join`.
  They are `tests/rc_shared_cycle_*`, listed in `tests/leaks_allow.txt` until
  the collector ends them clean. The steady count comes with step 3.
- [x] **2. The count word and the guard,** with no collector. Measure `bench/`
  before and after, and channel send and receive. Stop here if an HTTP or JSON
  benchmark loses more than 2%.
- [x] **3. The collector,** with channels and joins, behind
  `SLANG_SHARED_CYCLES=1`. `SLANG_SHARED_CYCLES_AT=n` collects every `n`
  suspects, for tests that want it running all the time.
- [x] **4. Stress it:** tasks changing one shared graph under a mutex, and
  passing its nodes through channels, while collections run all the time, for
  10 minutes each under `--asan` and `--race`, on x86_64 and arm64.
- [ ] **5. On by default,** with the README, `llms-small.md` and the comments
  in `sl_orc.c` updated.

**Done when:**

- the step 1 tests end with zero live blocks;
- the stress test is clean on both architectures;
- no pause longer than 1 ms is seen in a 5 ms timer while a graph of 100,000
  shared objects is collected (**not met as written**: see "Pauses" above. The
  same timer has such ticks with the collector off too);
- no benchmark in `bench/` loses more than 2%.

## Decided

1. This approach, rather than pausing every task.
2. About 14 ns more for each store into a shared object of a cyclic type.
3. Channel queues and `join` results are covered from the first version.
