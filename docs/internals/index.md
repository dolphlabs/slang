# How it works

> The compiler pipeline, the collector, the scheduler.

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
   Their C runtimes are `runtime/sl_<name>.c`. `json` uses
   `dispatch.c` because decode/encode are generic over the target
   type. Adding a fixed-signature package is a `pkg_<name>/` directory,
   a `runtime/sl_<name>.c` file, and one line in `loader.c`.
5. **Driver** (`src/main.c`) — glues it together and shells out to
   `cc`. Because GCC/Clang compile the generated C, you get their full
   optimizer for free.

   **Large stack frames.** A task starts on an 8KB stack that grows only at a
   safepoint, which runs after the current function's frame already exists.
   How big a frame is depends on the C compiler: clang gives every call site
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
   struct needs more stack than a safepoint leaves free, and without a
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
time: a 21k-line service rebuilds in about 16 s instead of 73 s. The program
runs slower (about 1.6x the CPU per request on that service), so it is for
the edit-and-rerun loop -- `zokor watch` builds this way -- and never for
what you deploy. Unoptimized frames are several times bigger, so a dev build
also starts tasks on a 32KB stack with a 16KB safepoint margin, guards
frames over 8KB, and is cached apart from the release build of the same
program.

Inspect what slang generates:

```sh
./slangc examples/hello/main.sl --emit-c && cat main.gen.c
```

## Memory management

Compiled programs embed a deterministic **Scope-Owned (Tri-Tier)**
memory runtime (`runtime/sl_rc.c`, `runtime/sl_arena.c`,
`runtime/sl_orc.c`) with zero stop-the-world GC pauses and no `libgc`
dependency. `main()` registers the thread, starts the worker pool, and
switches into the main task.

Every allocation is statically routed by `slangc`'s escape analysis
(`src/codegen/escape.c`) through three tiers:

- **Tier 1 (Stack & Implicit Borrow):** Non-escaping `gc struct`s and
  small `[T]` arrays (`<= 16` elements) lower directly to C stack frames
  (0 ns alloc/free). Interprocedural `param_no_escape` / `param_no_retain`
  summaries keep values on the stack even when passed to read-only helpers
  and methods.
- **Tier 2 (Per-Task Bump Arena, `runtime/sl_arena.c`):** Scope-bounded
  allocations and large non-escaping structs (`> 16` fields) allocate from
  a lock-free per-task bump-pointer slab (~2 ns) with automatic O(1)
  `sl_t2_arena_save` / `sl_t2_arena_rewind_fast` checkpoints around loops
  and functions, plus explicit `runtime.arena_scope()` / `runtime.arena_reset()`
  hooks for HTTP request and actor command boundaries.
- **Tier 3 (Isolated Owned Heap, `runtime/sl_rc.c`):** Escaping objects
  use a lock-free thread-local size-class freelist with an 8-byte header
  and non-atomic reference counting by default (upgraded to atomic RC via
  `SL_HDR_SHARED` only when aliased across `spawn` or `chan_send`).
  Iterative drop worklists prevent stack overflow on deep graphs.
- **Cycle Collection (`runtime/sl_orc.c`):** Compile-time type-graph SCC
  analysis tags only potentially cyclic types with `SL_HDR_CYCLIC`;
  acyclic types pay zero cycle-collector overhead, while cyclic graphs are
  reclaimed per-task via Bacon-Rajan trial deletion.
- **Source Compatibility:** `gc struct` remains accepted as an alias for
  heap-owned reference structs so all existing Slang code compiles unchanged.
- **Verification:** Pass `--mem-verify` to assert zero leaked Tier 3
  allocations at process exit.
  with no pacing: for tests, since a rooting bug only shows when a
  collection lands at the one safepoint where an object is unrooted.
  `SLANG_GC_NURSERY_KB=n` does the same for minors.
- `SLANG_GC_VERIFY_MINOR=1` checks every minor against a full mark and
  reports any live young object it missed, with the kind of old
  container holding it -- a store with no write barrier. It prints
  `missed=` at exit; the suite requires 0.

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
  sl_core.c sl_gc.c sl_containers.c sl_sched.c sl_pool.c
  sl_time.c sl_net.c sl_tls.c sl_json.c sl_proc.c sl_fs.c
stdlib/        slang-source packages (`import "http"`, `import "byteutil"`;
             `import "log"` is a native package — no source files)
examples/      one directory per example program
tests/         language tests plus tests/runtime/ (no slangc)
Makefile       build/test/clean
```

---

slang is built and maintained by **Dolphlabs** (Dolph Tech Limited) — https://dolphlabs.com
