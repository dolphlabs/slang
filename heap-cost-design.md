# Making short-lived strings and maps cheap

Status: steps 1 and 2 are built and are in 0.4.8. The stack (step 3) is
left for a later release: see "Results", at the end. The sections before it
are the proposal as it was written, with numbers from prototypes.

## The question

Strings, maps and temporaries always go on the heap (README, "Expect the
heap"). Most look as if they could live on the stack. How many could, what
would it save, and is it the best way to save it?

## What was measured

A probe recorded, for every allocation, the slang function that made it and
whether it was freed before that function returned. Five programs that do
ordinary backend work, one worker:

| program | allocations | freed before the function returns |
|---|---:|---:|
| `api`: decode an order, build a reply | 2.4 M | 75% |
| `jsonx`: decode, change, encode | 3.3 M | 100% |
| `words`: split text, count in a map | 14.2 M | 100% |
| `log`: split `key=value` lines, build a message | 9.2 M | 96% |
| `tmpl`: render an HTML template | 4.8 M | 32% |

So most allocations are short-lived, and most of those are 32 bytes or less.

But one string allocated and freed takes about 20 ns, against 1 ns for the
stack, and little of the 20 is needed:

- Preemption is turned off and on three times, at 3.7 ns each. The counter is
  changed with an atomic read-modify-write, though only the thread running
  the task changes it.
- A string goes through the general destructor, which looks for fields to
  drop. A string has none.
- `to_str(int)` takes 80 ns, because it calls `snprintf`.
- An empty map is six allocations and takes 170 ns.

## Two ways to save it

**Make each allocation cheaper.** Four changes, all in the runtime: a plain
counter, strings freed directly, digits written by hand, and a map's five
buffers in one block. CPU time, best of 6 or 7 runs, with the same output:

| program | Mac now | Mac after | Linux now | Linux after |
|---|---:|---:|---:|---:|
| `api` | 133 ms | 97 ms (-27%) | 152 ms | 112 ms (-26%) |
| `jsonx` | 217 ms | 174 ms (-19%) | 218 ms | 163 ms (-25%) |
| `words` | 698 ms | 473 ms (-32%) | 712 ms | 430 ms (-40%) |
| `log` | 413 ms | 277 ms (-33%) | 437 ms | 276 ms (-37%) |
| `tmpl` | 370 ms | 272 ms (-27%) | 408 ms | 297 ms (-27%) |

(Apple clang on an arm64 Mac; GCC 15 on arm64 Linux in Docker. The Mac was
also running tests, so small differences mean nothing. x86_64 is not measured.)

**Put them on the stack.** This reaches fewer than the first table suggests. A
string held by a list or a map cannot be on the stack unless its holder is,
and `split` returns a list of them. Counting by hand what a simple safe rule
reaches (a string that is only read, then dropped): 17 of the 71 allocations
in a round of `words`, and 5 of the 46 in `log`. Once allocation is cheaper,
at about 12 ns, that is worth roughly 9% and 4%.

It also costs more to get right. A string's size is not known when compiling,
so each one needs a small buffer and a way to fall back to the heap. A mistake
in the rule is a pointer to a dead stack frame.

## Proposal

1. **The four runtime changes**, each its own pull request with its own
   numbers. Every program gains, and no program has to change.
2. **One allocation for `a + b + c + d`.** Today each `+` makes a string and
   all but the last are thrown away. Add up the lengths and allocate once.
   This removes those temporaries, where the stack would only make them
   cheaper. Not measured yet.
3. **Measure again**, then decide on the stack. If read-only temporaries still
   cost 5% or more in these programs, put strings of up to 32 bytes there.
   Maps stay on the heap: one block makes them cheap enough.

## What could go wrong

- **The counter.** The preemption signal can arrive between reading and
  writing it. The handler acts only when it reads 0, and puts back what it
  adds before the task goes on, so the write that follows is still right. It
  needs the preemption stress tests on x86_64 and arm64, and the ThreadSanitizer
  run, before it is merged.
- **A map's single block.** Growing and dropping must free one block, not five.
  The shared-cycle collector reads the buffers, so its tests must pass too.
- **Strings freed directly.** Only a string that is not shared and has one
  owner takes the short way. `--mem-verify` still counts every free.

## Done when

- Each of the five programs uses at least 15% less CPU than 0.4.7, on Linux
  x86_64 and arm64.
- The five programs are in `bench/`, so that the numbers can be repeated.
- The full suite, the sanitizer and race runs, and the leak checks pass.

## Results

Measured on 29 December 2026, after both steps. The programs are in
`bench/alloc`; there `api`, `jsonx`, `log` and `tmpl` are called `orders`,
`reshape`, `logs` and `page`. CPU time on one worker, best of 6 runs on an
arm64 Mac and best of 8 on arm64 Linux (GCC 15, in Docker):

| program | Mac 0.4.7 | Mac now | Linux 0.4.7 | Linux now |
|---|---:|---:|---:|---:|
| `orders` | 128 ms | 93 ms (-27%) | 152 ms | 113 ms (-26%) |
| `reshape` | 211 ms | 152 ms (-28%) | 223 ms | 163 ms (-27%) |
| `words` | 765 ms | 479 ms (-37%) | 716 ms | 427 ms (-40%) |
| `logs` | 405 ms | 240 ms (-41%) | 441 ms | 246 ms (-44%) |
| `page` | 364 ms | 261 ms (-28%) | 409 ms | 271 ms (-34%) |

x86_64 was not timed. The test suite passes there.

`words`, `logs` and `page` also make 16 to 17% fewer allocations, from the
one-block map and the single allocation for a chain of `+`. The other two make
as many as before, and each costs less.

**What the stack could still save.** The probe counted the strings of up to 32
bytes that are freed by the function that made them, were never shared, and
were never owned by a list, a map or a struct. That is the most a safe rule
could reach. Each costs about 12 ns on the heap and 1 ns on the stack:

| program | such strings | of all allocations | most it could save |
|---|---:|---:|---:|
| `orders` | 0.2 M | 8% | 2.4% |
| `reshape` | 0.3 M | 9% | 2.2% |
| `words` | 3.4 M | 29% | 7.8% |
| `logs` | 0.2 M | 3% | 0.9% |
| `page` | 0.2 M | 5% | 0.9% |

**Decision: not now.** Only `words` is over the 5% line, and those are upper
limits: the compiler would have to prove every case, and the small buffers are
not free. In `words` they are the results of `strings.to_lower`, which copies
even when nothing changes. Returning the same string then would remove the
allocation instead of moving it, without the risk of a pointer to a dead stack
frame. Look at that first, then measure again.

**After 0.4.8.** `to_lower`, `to_upper`, `trim`, `trim_start` and `trim_end`
return the string they were given when there is nothing to change. `words` uses
22% less CPU than in 0.4.8 (476 ms to 371 ms, arm64 Mac). The other four
hardly use them and did not change.
