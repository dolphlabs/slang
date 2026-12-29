# How it works

> The compiler pipeline, memory management, the scheduler.

## How it works

```
main.sl ──loader──> packages ──lexer/parser──> ASTs ──codegen──> main.gen.c ──cc──> ./main
```

1. **Loader** (`src/loader.c`) — resolves imports (local directory,
   native package, stdlib, then `slang.project` pins), scans package directories for `.sl`
   files (in deterministic sorted order), merges them per package, and
   detects cycles via canonical paths.
2. **Lexer** (`src/lexer.c`) — tokenizes source into identifiers,
   keywords, literals, and operators.
3. **Parser** (`src/parser.c`) — recursive-descent parser producing an
   AST (`src/ast.h`).
4. **Code generator** (`src/codegen/`) — walks the ASTs, performs type
   inference and semantic checks (including `pub` enforcement), and
   emits readable C. The runtime in `runtime/` (reference counting,
   scheduler, pool, containers, native packages) is real C, spliced
   into every generated file so the binary stays self-contained. Split
   by concern: `core.c`, `infer.c`, `expr.c`/`stmt.c`, `program.c`,
   `escape.c`/`move.c` (where values live and when they move), and
   `native.c` (`NatSig` dispatch). `internal.h` holds the shared `CG` struct.

   Native-package *signatures* live under `src/codegen/pkg_<name>/`.
   Their C runtimes are `runtime/sl_<name>.c`, each with a header of the
   same name declaring what the rest of a program may use. `json` uses
   `dispatch.c` because decode/encode are generic over the target
   type. Adding a fixed-signature package is a `pkg_<name>/` directory,
   a `runtime/sl_<name>.c` file and its header, and one line in `loader.c`.
5. **Driver** (`src/main.c`) — glues it together and shells out to
   `cc`. Because GCC/Clang compile the generated C, you get their full
   optimizer for free.

   **Stack growth.** A task starts on a 4 MB stack (`SL_TASK_INITIAL_STACK_SIZE`)
   with a guard page below it, and the stack grows by moving: the runtime
   maps one at least twice the size, copies the old stack to its top, and
   rewrites every pointer into the old range -- frame pointers, the panic
   and recover chains, saved registers, and any stack word holding an
   old-stack address. It grows at a checkpoint (calls that may block or run
   long, and loop back-edges) when fewer than `SL_TASK_GUARD_MARGIN` bytes
   are left, and when a task runs into its guard page between checkpoints:
   the fault handler grows the stack and the faulting instruction runs
   again, so deep recursion works at any depth memory allows. While a
   task's wait node is on a channel's or a mutex's list (a `select` keeps
   its nodes on several channels while it runs) another thread holds the
   node's address, so the stack is not moved then, and a fault in that
   window is fatal as before. Under `--asan` and `--race`, whose runtimes cannot follow a stack
   moved inside a signal handler, every function that is not a leaf checks
   the stack on entry instead. One gap remains: a stack address that the C
   compiler keeps only in a vector register is not rewritten.

   **Large stack frames.** A checkpoint runs after the current function's
   frame already exists, so a frame bigger than the margin left could skip
   past it. How big a frame is depends on the C compiler: clang gives every call site
   its own spill slot and inlines callees into their caller, so a function
   with a few hundred call sites can need more than the whole stack and used
   to die with `SIGBUS` before printing anything (gcc gave the same C a frame
   of a few hundred bytes). The driver therefore asks the compiler for the
   real frame of every function (`-Wframe-larger-than`, read from clang's and
   gcc's own reports). A slang function reported over the limit is
   regenerated behind a thin wrapper that grows the stack *before* the
   function is entered, and the program is compiled a second time. So is
   the C slangc generates for `json.decode`/`json.encode`, `pg.rows_as` and
   `inspect`, whose frames grow with the type: a decoder for a 200-field
   struct needs more stack than a checkpoint leaves free, and without a
   guard the task ran into its guard page. The
   guards a build ends with are kept in the cache
   (`~/.cache/slang/frames/`, or `$SLANG_CACHE/frames/`, one small file per
   program) and applied up front the next time the same program is built,
   so a rebuild compiles once; every compile still checks the frames, and
   one that has outgrown its guard is regenerated as before. A guard is
   sized in whole 4KB pages, as the stack grows, so a frame that changes by
   a few bytes costs no compile. Programs with no large frame pay nothing,
   and `--emit-c` output has no guards. The limit is 1536 bytes;
   `SLANG_FRAME_LIMIT` overrides it (the tests set a tiny one to put a
   guard on nearly every function).

**Development builds.** `--dev` (or `SLANG_DEV=1` in the environment)
compiles the generated C at `-O0` without LTO, which is most of a build's
time: after a one-line edit, a 41k-line service rebuilds in about 2.5 s
instead of 80 s (Apple M1 Pro; a first, cold build takes 4 s against
165 s). The program runs slower (about 1.6x the CPU per request on that
service, measured before reference counting), so it is for
the edit-and-rerun loop -- `zokor watch` builds this way -- and never for
what you deploy. Unoptimized frames are several times bigger, so a dev build
also checks the stack with a 16KB margin (2KB in a release build), guards
frames over 8KB, and is cached apart from the release build of the same
program.

Inspect what slang generates:

```sh
./slangc examples/hello/main.sl --emit-c && cat main.gen.c
```

## Memory management

Compiled programs manage memory by reference counting, with no
stop-the-world pauses and no `libgc` dependency. `main()` registers the
thread, starts the worker pool, and switches into the main task.

Plain structs, `opt` and `result` are values: they allocate nothing
themselves, though a string inside one does.
Everything else that needs memory gets it from one of three places:

- **Heap (`runtime/sl_rc.c`):** where nearly all allocations go: strings,
  maps, lists that grow, and any object that may outlive its function. The
  compiler places the retains and releases, and the last release frees the
  object there and then. Counts are non-atomic until an object is shared
  with another task (`spawn`, `chan_send`), and atomic after that. Freed
  blocks are kept per thread by size and reused, each with a 16-byte header
  (the block's size, then an 8-byte count and type word). Drops use a
  worklist, so freeing a deep graph does not overflow the stack.
- **Stack:** escape analysis (`src/codegen/escape.c`) looks at a local
  bound to a `gc struct` literal, a new `gc T` or `own T` box, or a list
  literal of up to 16 elements that hold no counted references. If the value
  provably stays in its function it lives in the C stack frame. Passing it
  to a function that only reads it is fine: each function has a summary of
  which parameters it keeps.
- **Per-task arena (`runtime/sl_arena.c`):** for a `gc struct` local that
  does not outlive its function but is unsuited to the stack (more than 16
  fields, or a callee takes a counted reference to it). The arena grows in
  64 KB slabs and is rewound at the end of the loop body or function.
  `runtime.arena_scope()` and `runtime.arena_reset()` rewind it by hand.
  This is separate from `arena_new`, which you create and size yourself.

**Expect the heap.** In December 2026, the compiler put 38% of the 396
eligible places in the standard library and tests on the stack, and 2 of
them in the arena. Counted at run time over 78 test programs, less than 1%
of allocations were on the stack and none in the arena, because strings, maps
and temporaries are not eligible.

A heap allocation is cheap. On an arm64 Mac, making and freeing a short string
takes about 12 ns, and an empty map about 70 ns. `a + b + c` on strings makes
one string, not two. To avoid allocating in a hot path, use plain structs, or
an `arena_new` you reset between rounds. `heap-cost-design.md` has the
measurements.

Also:

- **Cycle Collection (`runtime/sl_orc.c`):** Compile-time type-graph SCC
  analysis tags only potentially cyclic types with `SL_HDR_CYCLIC`;
  acyclic types pay zero cycle-collector overhead, while cyclic graphs are
  reclaimed per-task via Bacon-Rajan trial deletion.
- **Shared cycles (`runtime/sl_scc.c`):** Cycles among objects that tasks
  share, including those through a channel's queue or a `join`'s result, are
  freed by a collector on a thread of its own, while the program runs. A
  program with no type that can be in a cycle has neither the thread nor the
  checks. `shared-cycles-design.md` has the algorithm and why it is safe.
- **Source Compatibility:** `gc struct` remains accepted as an alias for
  heap-owned reference structs so all existing Slang code compiles unchanged.
- **Panics:** a panic frees what the functions it leaves were holding.
  Each function with something to drop links an unwind frame into its
  task; the frame names each slot (an `own` box, an arena, a counted
  local, a value built mid-expression, a pending `defer`) by address, so
  the panic walks the chain innermost first, runs the defers and drops
  the rest, as the language tour describes under `panic`.
- **Verification:** Pass `--mem-verify` to assert that no heap
  allocation is left at process exit.

## Project layout

```
src/
  common.h       allocation helpers, growable string buffer, file I/O
  loader.h/.c    package discovery, merging, cycle detection
  lexer.h/.c     tokenizer
  ast.h          AST node definitions
  parser.h/.c    recursive-descent parser
  rtpath.h/.c    locate runtime/ next to slangc
  codegen.h      public codegen API (codegen_program, and the frame guards)
  codegen/       type checking + C emission
  main.c         driver: flags, invokes cc
runtime/       real C runtime spliced into generated programs
  sl_core.c sl_rc.c sl_arena.c sl_orc.c sl_containers.c
  sl_sched.c sl_pool.c sl_time.c sl_net.c sl_tls.c sl_json.c ...
stdlib/        slang-source packages (`import "http"`, `import "byteutil"`;
             `import "log"` is a native package — no source files)
examples/      one directory per example program
tests/         language tests plus tests/runtime/ (no slangc)
Makefile       build/test/clean
```

---

slang is built and maintained by **Dolphlabs** (Dolph Tech Limited) — https://dolphlabs.com
