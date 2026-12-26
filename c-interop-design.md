# C interop design

Status: accepted. Phases 0 to 2 have shipped on `main`; the rest of the
syntax below does not compile yet.

## Goal

**Use any C library from slang, and call slang from any language, without
giving up slang's safety or stalling a server.**

`extern` becomes the one word that means "C's rules apply here":

| You write | It means |
|---|---|
| `extern fn f(..);` | f is defined in C (exists today) |
| `extern fn f(..) { .. }` | f is defined here, callable from C |
| `extern struct T { .. }` | T has C's layout |
| `extern fn(A) -> R` as a type | a C function pointer |
| `blocking extern fn f(..);` | f may take long: do not hold a worker |

What sets it apart from cgo and most FFIs:

1. A slow C call does not stall other requests.
2. A callback that could wait where it must not is a **compile error**.
3. Bindings can be checked against the real C header at build time.
4. A slang library installs no signal handlers in its host.

## Where we started

What it was before phase 0, measured with slangc 0.4.4 on macOS arm64. The callback rows used a scratch
compiler with the type check on function parameters removed.

| Case | slangc 0.4.4 |
|---|---|
| Struct by value or by pointer | compile error |
| Function as a parameter | compile error |
| Library output, exported functions | not possible |
| Plain extern call | 13.8 ns |
| Callback from C, on a worker | runs, 1.3 ns |
| Panic in a callback | ends the whole process, even in a joined task |
| `time.sleep` in a callback, 64 tasks | SIGSEGV |
| Callback on a thread C created | SIGSEGV at the first allocation |
| 8 C calls of 300 ms, 4 workers | a 5 ms sleep elsewhere takes 300 ms |
| Two `-> str` calls sharing a C static buffer | the first `str` changes |
| `-> str` when C returns NULL | SIGSEGV |

The last three affected programs already in use. Phase 0 fixed the two string
bugs and phase 1 the stall.

## 1. C strings

- `-> str` copies at the boundary, so the result is immutable like any `str`.
  NULL panics, naming the function and suggesting `opt[str]`.
- `-> opt[str]` copies, and NULL is `none`.
- A string the caller must free is declared `-> rawptr` and read with
  `c.take_str(p)`, which copies it and frees the original.

## 2. Structs

```slang
extern struct Timeval {
    sec: i64,
    usec: i64,
}

extern fn gettimeofday(t: ptr[Timeval], tz: rawptr) -> i32;

let t: Timeval = c.zero();
gettimeofday(&mut t, nullptr);
```

- Passed and returned by value, by `ptr[T]`, and nested.
- Fields: numbers, `bool`, `rawptr`, `ptr[T]`, C function pointers, other
  extern structs, and fixed arrays `[u8; 16]`. Not `str`, lists or maps:
  C cannot count references. A `char *` field is a `rawptr`, read with `c.str`.
- Otherwise an ordinary value struct: copied on assignment, may have methods.
- Fixed arrays exist only as extern struct fields at first. They are
  bounds-checked.
- Not covered: unions, bitfields and packed structs. Use `rawptr` or a C shim.

`c.zero()` takes its type from the context, as `none` and `[]` do: slang has
no type arguments at a call.

Reading a field through a `ptr[T]` of one needs `unsafe`, as `*p` does.

Why a separate keyword, when plain structs already happen to use C's layout:
it makes the layout a promise, and rejects a field C cannot hold where the
struct is declared.

## 3. Callbacks

```slang
import "c";

gc struct Rows { names: [str] }

extern fn sqlite3_exec(db: rawptr, sql: str,
                       cb: extern fn(rawptr, i32, ptr[rawptr], ptr[rawptr]) -> i32,
                       ctx: rawptr, errmsg: ptr[rawptr]) -> i32;

fn on_row(ctx: rawptr, n: i32, vals: ptr[rawptr], cols: ptr[rawptr]) -> i32 {
    let rows: Rows = c.get(ctx);
    unsafe { push(rows.names, c.str(*vals) ?? ""); }
    return 0;
}

let rows = Rows { names: [] };
let h = c.hold(rows);
sqlite3_exec(db, "select name from users", on_row, h, nullptr);
c.drop(h);
```

There are no closures, so state travels through C's `void *` argument.
`c.hold(x)` keeps `x` alive and returns a handle, not an address. `c.get`
checks it: a stale handle or one of another type panics instead of
corrupting memory.

slangc emits a small C entry function for each slang function named where an
`extern fn(..)` is expected. It handles two cases.

**On a slang worker** (C called back during an extern call): the function runs
directly, on the same native stack.

- *Waiting is a compile error.* C's frames occupy the worker's stack, so the
  task cannot park. slangc follows the calls and reports:

  ```
  main.sl:9: error: callback 'on_row' may wait: it calls chan_send at main.sl:14;
  declare 'sqlite3_exec' as 'blocking extern fn', or use select with default
  ```

  A call through a function value counts as one that may wait. Where slangc
  cannot see which call runs a callback (a struct's field, a C function that
  only registers it), a callback that may wait panics when C calls it on a
  worker.
- *A panic does not cross C frames.* The entry function catches it and returns
  zero to C. Later callbacks in the same call return zero without running, and
  the panic continues in the task once C returns.

**On any other thread** (a library's own thread, or a blocking call): the
function runs as a new slang task while the C thread waits for its result.
It may wait, lock and use channels. A panic ends that task, is logged, and
returns zero to C.

## 4. Slow C calls

```slang
blocking extern fn PQexec(conn: rawptr, sql: str) -> rawptr;
```

The call runs on a separate, growing and capped thread pool
(`SLANG_BLOCKING_THREADS`, 512) while the task parks, at about 13 us a call. `crypto`'s key-derivation threads already work this way. Arguments that
point into the task's stack stay valid, since a parked task's stack does not
move. Plain `extern fn` stays the fast path.

A library that needs the *same* thread for every call (OpenGL, some database
drivers) is not covered yet.

## 5. Checking bindings against the header

```slang
include "sys/time.h";

extern struct Timeval `c:"struct timeval"` {
    sec: i64 `c:"tv_sec"`,
    usec: i64 `c:"tv_usec"`,
}
```

With `include`, slangc compiles a small extra C file holding the header and
one assertion for each size, field offset and function signature. A mismatch
is reported as a slang error at the declaration. That file is separate, so the
header cannot clash with the runtime. Without `include`, nothing is checked,
as today.

As built, the file holds answers rather than assertions, so that an error can
say what C has: slangc reads the header's declarations from `cc -E`
(`src/cheader.c`), asks the compiler for sizes, signs and offsets as constants
in an object file, and reads them from there. Nothing runs, so it works when
cross-compiling.

`link` also accepts a C file, for shims: `link "./shim.c";`.

## 6. Library output

```slang
// pricing.sl
extern fn price_quote(sku: str, qty: int) -> result[int, str] {
    if qty < 1 { return err("qty must be positive"); }
    return ok(qty * 1999);
}
```

```sh
slangc pricing.sl --lib shared -o libpricing    # .so or .dylib, and pricing.h
slangc pricing.sl --lib static -o libpricing    # .a, and pricing.h
```

```c
/* pricing.h, generated */
int  price_quote(const char *sku, int64_t qty, int64_t *out, char **err);
void pricing_free(void *p);   /* strings and buffers returned by this library */
void pricing_stop(void);      /* finish running calls, stop the threads */
```

| slang | C |
|---|---|
| numbers, `bool`, extern structs | the same |
| `str` parameter | `const char *`, copied in |
| `bytes` parameter | `const uint8_t *`, `size_t`, copied in |
| `str` result | `char *`, freed with `pricing_free` |
| `result[T, str]` | returns 0 (ok) or 1 (error), with `out` and `err` parameters |

- **Panics.** From a function returning `result`, a panic becomes the error.
  From any other, it prints and aborts: there is no honest value to return.
- **Runtime.** Starts on the first call, so a host that forks before calling
  in is fine. A call after a later fork fails with a clear message.
- **Signals.** Library builds install no handlers. Stack growth uses the
  entry checks that `--asan` builds already use, preemption happens at
  checkpoints only, and SIGPIPE is blocked on slang's own threads.
- **Symbols.** Only exported functions are visible, so two slang libraries
  can share a process.
- **Top-level statements** are a compile error in a library.

## The `c` package

`c.str(p) -> opt[str]`, `c.take_str(p)`, `c.bytes(p, n)`, `c.zero() -> T`,
`c.size_of(v)`, `c.alloc() -> ptr[T]`, `c.free(p)`, `c.hold(x)`, `c.get(h)`,
`c.drop(h)`.

## Build order

Each phase ships by itself, with tests that fail before it.

- [x] **0. Fix what ships today:** copy C strings, handle NULL (#803), free
  temporary arguments (#804).
- [x] **1. `blocking extern fn`.** Useful to servers at once, and callbacks need it.
  A 5 ms sleep beside eight 300 ms calls: 300 ms before, 6 ms after.
- [x] **2. `extern struct`, fixed arrays, the `c` package, `link "./x.c"`.**
- [x] **3. Callbacks:** entry functions, the waiting check, panics, foreign threads.
  7 ns a callback on a worker; a plain extern call is unchanged at 13.9 ns.
- [x] **4. Library output:** the runtime without signal handlers, exports and
  the generated header. About 3 us a call from the host, which runs as a task.
  The entry checks cost a function that only recurses 3x (`fib(38)` 120 to
  355 ms), JSON and struct work nothing measurable.
- [x] **5. `include` checks.** About 0.1 s a build for a file that has one.
- [x] **6. `slangc bind foo.h`,** which writes the declarations from a header.
  `sqlite3.h`: 280 functions, 23 structs and 509 constants in about a second.

slang-analyser needs the new syntax in phases 1 to 5.

## Done means

- An example that uses SQLite with callbacks, and a slang library called from
  Python and Go, all in CI.
- The plain extern call is no slower than 13.8 ns on the same machine.
- A callback on a worker costs under 10 ns.
- With 4 workers and 8 blocking calls of 300 ms, a 5 ms sleep elsewhere
  finishes in under 10 ms.
- Callback and library tests pass `tests/leaks.sh`, `tests/sanitize.sh` and
  `tests/race.sh`.

## Main risks

- **Library mode without signal handlers** is the largest change. It needs a
  measurement of what the stack checks cost before phase 4 is committed to.
- **The waiting check** may reject safe callbacks that call through function
  values. If so, add a way to vouch for one.
- **Foreign-thread callbacks** cost a task switch and a thread wake each.
  Libraries that call back very often from their own threads will feel it.
