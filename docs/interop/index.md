# C interop

> Calling C, and the safety rules that come with it.

## C interop

slang already transpiles to C and shells out to `cc`, so calling into
existing C libraries is a thin layer on top of that, not a new
ecosystem: declare the C function's signature, tell the linker which
library to pull in, and call it like any other function.

```slang
link "sqlite3";   // -> '-lsqlite3' on the final cc invocation

extern fn sqlite3_libversion() -> str;
println(sqlite3_libversion());
```

- **`extern fn name(params) -> ret;`** declares a C function with no
  body — it calls the real, unmangled C symbol directly. `int`,
  `i8..u64`, `f32`, `float`, `bool`, and `str` already share their C
  representation, so they marshal for free. `bytes` does not
  auto-decay (it is a boxed struct internally); pass `bytes_ptr(b)`
  and `len(b)` as two separate `rawptr`/`i32` arguments instead of
  inventing implicit multi-argument expansion for one type.
- **A returned `str` is a copy.** C may overwrite, share or free its own
  buffer afterwards. Declare the return type `opt[str]` when the C function
  can return NULL, which becomes `none`; NULL for a plain `str` is a panic.
  slang never frees the C original, so when the caller is meant to free it,
  declare the return as `rawptr` and read it with `c.take_str`, or with
  `c.str` and then the library's own free.

  ```slang
  extern fn getenv(name: str) -> opt[str];
  println(getenv("NO_SUCH_VARIABLE") ?? "unset");
  ```
- **`blocking extern fn`** is for C that may take long: a database client,
  a file on a slow disk, a big computation. A plain extern call keeps its
  worker thread until C returns, so a few slow ones at once stop every other
  task. A blocking one runs on a separate thread while the task parks, as it
  would in `net` or `time.sleep`:

  ```slang
  blocking extern fn usleep(microseconds: u32) -> i32;
  usleep(1000);
  ```

  It costs about 13 us a call instead of 14 ns (Apple Silicon), so keep
  plain `extern fn` for quick functions. Threads start as they are needed, up to
  512 (`SLANG_BLOCKING_THREADS`); past that, calls wait their turn. Two calls
  from one task may run on different threads, so a C library that must stay on
  one thread, or that leaves its error in a thread-local, needs a plain
  `extern fn`.
- **`rawptr`** is an opaque foreign pointer (`void *`) for handles a C
  library owns, like `sqlite3*` or `FILE*`. It can be passed around
  and compared against **`nullptr`**, nothing else — no arithmetic,
  no field access, no dereference. A `rawptr` is never GC-owned: if a
  C library allocated it, free it through another `extern fn`, not by
  letting it go out of scope.
- **`link "name";`** is a top-level directive (parsed like `import`)
  that adds `-lname` to the `cc` invocation. Non-default search paths
  go through `LIBRARY_PATH`/`CPATH`, which `cc` already honors — no
  separate slangc flag for that.
- **`link "./shim.c";`** compiles a C file of the package's own and links
  it in, for a few lines of glue a binding needs. The path is relative to the
  package and cannot leave it.
- **`extern struct`** has C's layout, so it can be passed to and returned from
  C by value, or by `ptr[T]` for C to fill in:

  ```slang
  import "c";

  extern struct Timeval { sec: i64, usec: i64 }
  extern fn gettimeofday(t: ptr[Timeval], tz: rawptr) -> i32;

  let t: Timeval = c.zero();
  gettimeofday(&mut t, nullptr);
  println(t.sec > 0);
  ```

  A field is a number, `bool`, `rawptr`, `ptr[T]`, another extern struct, or a
  fixed array such as `[u8; 16]`, whose elements are read and set by index
  (`t.name[i]`, bounds-checked) and counted with `len`. It cannot be a `str`, a
  list or anything else slang counts references to; a C `char *` is a `rawptr`,
  read with `c.str`. Otherwise it is an ordinary value struct: assigning it
  copies it, and it may have methods. The fields must match the C declaration
  in order and type; [`include`](#checking-against-the-header) checks that. Unions, bitfields and packed
  structs are not covered: reach those through a `link "./shim.c"`.
- **`ptr[T]`** is a pointer into C's memory. Reading through one, `*p` or
  `p.field`, needs an `unsafe` block, since C may have freed it.
- Only types with an unambiguous C representation may cross an
  `extern fn` boundary: numeric types, `bool`, `str`, `bytes`,
  `rawptr`, extern structs, `extern fn(..)`, and `ptr[T]` of those types. GC'd containers
  (`opt`, `result`, `map`, lists) and plain structs are rejected at compile
  time — their internal layout isn't something arbitrary C code should ever
  see.

The `c` package reads what C hands back: see [`c`](#c) under Standard packages.

**Callbacks.** `extern fn(A, B) -> R` is the type of a C function pointer.
Where one is expected, name a function:

```slang
import "c";

extern fn sqlite3_exec(db: rawptr, sql: str,
                       row: extern fn(rawptr, i32, ptr[rawptr], ptr[rawptr]) -> i32,
                       ctx: rawptr, err: rawptr) -> i32;

fn on_row(ctx: rawptr, n: i32, vals: ptr[rawptr], cols: ptr[rawptr]) -> i32 {
    let names: [str] = c.get(ctx);
    unsafe { push(names, c.str(*vals) ?? ""); }
    return 0;
}

let names: [str] = [];
let h = c.hold(names);
sqlite3_exec(db, "select name from users", on_row, h, nullptr);
c.drop(h);
```

There are no closures, so what the callback works on travels through C's
`void *` argument, as a handle from `c.hold`. The parameters are what C
passes: a `char *` is a `rawptr`, read with `c.str`. `nullptr` leaves a
callback out, and an `extern fn` can be named too (`free`, as a destructor).
It works the same in an extern struct's field.

- **During a plain `extern fn` call** the callback runs at once, on the same
  thread. It cannot wait there, since C is in the middle of its call: no
  channel, mutex, sleep or socket. slangc follows what it calls and rejects one
  that may wait, a call through a function value included. Declare the C
  function `blocking extern fn` to allow it, or use `select` with `default`.
  Behind a struct's field, or a C function that only registers the callback,
  slangc cannot see which call will run it; there the check is made when it
  runs, and is a panic.
- **From another thread**, C's own or that of a `blocking extern fn`, it runs as
  a task of its own while that thread waits for the result. It may wait.
- **A panic does not cross C.** C gets zero, and so do its later callbacks in
  that call, without running; when the C function returns, the panic goes on in
  the task that called it. From another thread it is reported, and C gets zero.

`tests/ffi_sqlite` uses SQLite this way, with callbacks for rows, an SQL
function and a sort order.

#### Checking against the header

An extern declaration is a promise about C, and a wrong one reads the wrong
bytes. `include` has slangc check every extern declaration in its file against
C headers:

```slang
include "sys/time.h";

extern struct Timeval `c:"struct timeval"` {
    sec: i64 `c:"tv_sec"`,
    usec: i64 `c:"tv_usec"`,
}
extern fn gettimeofday(t: ptr[Timeval], tz: rawptr) -> i32;
```

On a Mac that is an error, since `tv_usec` is an `int` there:

```text
main.sl:3: error: extern struct 'Timeval': field 'usec' is i64, but in C it is '__darwin_suseconds_t': write i32
```

- Checked are the number and types of a function's parameters, its result, a
  callback's own parameters, and a struct's fields: name, type, offset, and
  the size of the whole.
- **`` `c:"..."` ``** gives the name in C where it differs: after a struct's
  name (`struct timeval`, or a typedef's name) and after a field's type.
- `bytes` is an error, since C gets slang's own object rather than the data:
  declare `rawptr` and pass `bytes_ptr(b)`.
- `int` stands for any 64-bit C integer, `size_t` included; elsewhere the sign
  must match too. A union, or a struct whose fields do not
  matter, is a field of its size: `[u8; 16]`, or `[u64; 2]` where C aligns it
  to 8.
- A function that takes `...` can be declared with the parameters before it,
  and no more: slang cannot pass the rest the way C expects them.
- `include "./shim.h";` is a header beside the file. Others are found where
  the C compiler looks, and in `CPATH`.
- It covers one `.sl` file. Declarations in a file without an `include` are
  not checked, so a function no header has can go there.
- The headers are only read for this: they never meet the generated C, and a
  build takes about 0.1 s longer.

#### Writing the declarations from a header

`slangc bind` writes them: a header's functions, structs and constants, with
the `include` that keeps checking them.

```sh
mkdir sqlite
slangc bind sqlite3.h --link sqlite3 -o sqlite/sqlite.sl
```

```slang
import "sqlite";

println(sqlite.sqlite3_libversion() ?? "?");
println(sqlite.SQLITE_ROW);
```

The file is yours to edit: drop what you do not use, and make a function that
waits a `blocking extern fn`. What a header cannot say is filled in the safe
way:

- A `const char *` parameter is a `str`, and a result `opt[str]`, since it may
  be NULL. A `char *` is a `rawptr`: a buffer to fill, or a string to free
  with `c.take_str` or the library's own function.
- A pointer to a struct the header describes is a `ptr[T]`; to any other, a
  `rawptr`. `size_t` is an `int`.
- Constants are `int`: write `sqlite.SQLITE_OPEN_READONLY as i32` where a
  function takes an `i32`.
- A function with no slang form is a comment that says why: one that takes
  `...`, for example. A struct with bitfields or packed fields is a `rawptr`.
- `slangc bind ./shim.h` binds a header beside the file it writes.

#### Calling slang from C, Python and Go

An `extern fn` with a body is a C function. `--lib` builds a library of
them, and the header:

```slang
// pricing.sl
extern fn price_quote(sku: str, qty: int) -> result[int, str] {
    if qty < 1 { return err("qty must be positive"); }
    return ok(qty * 1999);
}
```

```sh
slangc pricing.sl --lib shared -o libpricing   # libpricing.so (.dylib on macOS), pricing.h
slangc pricing.sl --lib static -o libpricing   # libpricing.a, pricing.h
```

```c
#include "pricing.h"

int64_t cents;
char *err;
if (price_quote("tea", 3, &cents, &err) != 0) {
    fprintf(stderr, "%s\n", err);
    pricing_free(err);
}
```

Anything that can load a C library can use it; in Python:

```python
import ctypes as c
lib = c.CDLL("./libpricing.so")
cents, err = c.c_int64(), c.c_char_p()
if lib.price_quote(b"tea", c.c_int64(3), c.byref(cents), c.byref(err)):
    message = err.value.decode()
    lib.pricing_free(err)
    raise ValueError(message)
```

| slang | C |
|---|---|
| numbers, `bool`, `rawptr`, `ptr[T]`, extern structs | the same |
| `str` parameter | `const char *`, copied in |
| `bytes` parameter | `const uint8_t *` and a `size_t` length, copied in |
| `str` result | `char *`, for the caller to free with `<name>_free` |
| `bytes` result | `uint8_t *` and a `size_t *` for the length, freed the same way |
| `result[T, str]` | `int`: 0 and the value in `*out`, or 1 and the message in `*err` |

- **A panic** in a function that returns a `result` is the error. In any other
  it is printed and the process aborts: there is no honest value to return.
- **Any thread may call**, many at once. The function runs as a task, so it can
  spawn, wait on channels, sleep and use sockets; the calling thread waits for
  it. That costs a few microseconds a call, so export work, not getters.
- **The runtime starts on the first call**, and `<name>_stop()` ends it: it
  waits for running calls, then ends slang's threads. Calls after that fail.
- **Fork before the first call**, as a preforking server does. In a child
  forked later the threads are gone, and a call fails saying so.
- **Signals stay the host's.** The library installs no handlers, and its
  threads block signals, so Ctrl-C still reaches Python. Without a handler to
  grow a stack from, each function checks its own stack on entry: a function
  that does nothing but call itself takes up to three times as long,
  ordinary code about the same.
- **Only the exported functions are visible**, so two slang libraries can
  share a process, each with a runtime of its own. The name comes from `-o`:
  `libpricing` gives `pricing_free`.
- A library has no top-level statements, only `let` constants. A static
  library needs what slangc prints as `link with:`, and on Linux building one
  uses `objcopy`, from binutils.

An `extern fn` with a body works in an ordinary program too, for a C file it
links to call by name. An error or a string it returns there is freed with
`free`.

**C++ is out of scope for the compiler itself.** There's no
name-mangling/ABI support planned. Wrap the C++ library in your own
`extern "C"` shim (catching every exception at that boundary — an
uncaught C++ exception unwinding into C is undefined behavior) and
consume the shim exactly like any other C library above.

**Safety notes:**

- A pointer handed to C is not counted. A slang value whose *only*
  remaining reference lives in C memory is freed when its last slang
  reference goes, while C still holds it. Keep a live slang-side
  reference for as long as C may use any pointer it retains beyond the
  call. In particular, a temporary argument (`f("id-" + to_str(n))`, or
  `f(bytes_ptr(make()), n)`) is freed as soon as the call returns: if C
  keeps the pointer, put the value in a variable that outlives its use.
- A handle from `c.hold` keeps its value alive until `c.drop`. If C keeps a
  callback after the call that registered it, drop the handle only once C can
  no longer call it.
- **Safe OS-stack switching for `extern fn`.** A task's stack is moved
  when it grows, which C code holding pointers into it cannot survive. To
  keep deep C recursion or large C stack frames off it, every `extern fn` call
  automatically switches onto the current OS worker thread's native
  stack (`SL_RT_OS_STACK` on workers, or `main`'s stack) inside a
  preemption-disabled bracket and switches back on return. The task's
  own stack stays unmoved, so `ptr[T]` arguments pointing into a task
  frame remain valid across the call. Keep per-call C stack usage within
  the worker thread stack budget (256 KB on spawned workers).

See `tests/ffi/` for a complete example: a small hand-written C
fixture library (`lib.c`) built as a static archive, linked and called
from a slang program exercising `extern fn`, `link`, `rawptr`,
`bytes_ptr`, and `nullptr`.

## Packages (Go/Odin style)

A **package is a directory**: every `.sl` file inside it is compiled
together into one shared namespace, as if concatenated. Import paths
resolve to a directory next to the importer, then a native package,
then `stdlib/<path>`, then a pin in `slang.project`. Only the exact
path names a native package (`"json"` is the built-in; `"lib/json"` is
a directory), and a directory shadows a native package only if it
holds `.sl` files, so a `json/` folder of fixtures does not.

```slang
import "geometry";   // binds the name "geometry" in this file's scope
import "a/b/util";   // nested paths bind as "util"
import "geometry" as geo;   // optional alias; call as geo.area(...)

println(geometry.area(3.0, 4.0));   // qualified access
println(util.format(x));
```

**Exports are explicit.** Only declarations marked with `pub` are
visible to importers; everything else is private to its package:

```slang
// geometry/shapes.sl
pub fn area(w: float, h: float) -> float { ... }   // exported
fn scale(v: float) -> float { ... }                // private

// geometry/consts.sl
pub let pi = 3.14159;   // exported package constant
let secret = 42;        // private package global
```

Rules:

- Accessing a non-`pub` member from outside is a compile error.
- Within a package, members are used unqualified: `area(1, 2)`.
- In an imported package, top-level `let` becomes a package global;
  its initializer must be a constant literal.
- The entry point is the file you pass to `slangc`; its directory is
  the main package, and its top-level statements run in order in
  `main()`. Other files of the main package share its namespace.
- Duplicate names within a package, duplicate import bindings, and
  import cycles are all compile errors.
- Symbols are mangled per package (`sl_<pkg>_<name>`), so different
  packages can safely use the same names.
- A package's name is its directory's name made an identifier: any
  character other than a letter, digit or `_` becomes `_`, and a
  leading digit gets a `p_` prefix (`app.v2` → `app_v2`, `9lib` →
  `p_9lib`). The import *binding* is still the path's last element,
  so a directory whose name is not an identifier needs an alias:
  `import "lib.v2" as lib;`.
- Different directories are always different packages, even with the
  same name: `import "a/util";` and `import "b/util" as butil;` are two
  packages, and two libraries can each have their own `util`. When
  names clash, diagnostics show the later one with a suffix
  (`util_2`); native packages and the entry package keep theirs.

See `examples/pkgdemo/` for a complete multi-package project.

External packages are pinned in `slang.project` (walked up from the
entry file). Imports stay short. `slang.lock` holds content hashes
and is written by `slangc get`, never by hand. The file needs a `name` and
a `version` line as well as its pins; `slangc new` writes both.

```
name myserver
version 0.1.0

pkg foo git https://github.com/dolphlabs/foo tag v0.1.0
pkg bar git https://github.com/dolphlabs/bar tag v0.2.0 dir src
```

```slang
import "foo";
import "bar";
```

`dir <subdir>` points a pin at the package **inside** the repository,
for a library that also ships examples, docs and its own tests: only
that directory is compiled into your program, and nothing else in the
repository can affect your build. The subdirectory is a relative path
within the clone — `..`, absolute paths and empty segments are refused —
and the lock hashes the package's complete included tree, not just the
selected source directory.

A package author can keep non-runtime directories out of every consumer's
cache by listing them in that package repository's own `slang.project`:

```
name foo
version 1.2.0
exclude bench
exclude examples
exclude tests
```

Each `exclude` is one literal repository-relative directory; paths with
`..`, absolute paths, empty segments, or glob syntax are rejected. Do not
exclude the package directory selected by a consumer's `dir`; `slangc get`
refuses that pin. A directory inside it may be excluded (test fixtures, say)
as long as the package never imports it: an import that lands in an excluded
directory is a compile error naming the `exclude` line, because otherwise
`import "json"` from a package whose own `json/` was excluded would quietly
compile the standard `json` instead. The author sees that error first: the
same check runs in the package's own repository, where the directory is
still present and the import would otherwise compile, so a broken exclude
fails the author's build rather than a consumer's. Code that never ships
is exempt there: `*_test.sl` files, and anything inside an excluded
directory (a benchmark importing the package, a test program). `slangc get`
uses a shallow partial clone and sparse checkout so a Git server that supports
partial clones need not send excluded file contents. If it does not, slang
still omits those directories and Git metadata from the local cache, but the
first transfer may include them. The lock hash covers every retained file, so
editing included source is detected before compilation. Projects without
`exclude` keep the existing full-tree behavior.

`slangc get` clones each `pkg` line into `$SLANG_CACHE/pkg/<name>/<hash>`
(`~/.cache/slang` if unset), links `$SLANG_CACHE/pkg/<name>/<tag>` to it
(a `/` in the tag becomes `_`), and prints one line per package with
that typeable path — `zokor v0.1.0: /home/you/.cache/slang/pkg/zokor/v0.1.0/src`
— for reading a package's source or docs. Builds never go through the
link; they use the lock's hash. If a fetched package has its own
`slang.project`, those pins are fetched too and recorded only in
`slang.lock`. Compile does not hit the network. A missing lock, missing
cache, or hash mismatch is an error. Same short name at two git/tag
pairs is an error.

---

slang is built and maintained by **Dolphlabs** (Dolph Tech Limited) — https://dolphlabs.com
