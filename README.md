# slang

A statically typed language built primarily for server-side and
network programming.
`spawn` is M:N — green tasks on a worker pool, not a thread per
connection. Accept, recv, and send park. Memory is managed by
reference counting, with the retains and releases placed by the compiler
(`runtime/sl_rc.c`), so there are no stop-the-world GC pauses. Reference
cycles are collected per task by trial deletion (`runtime/sl_orc.c`), and
those among objects tasks share by a collector that runs beside the
program (`runtime/sl_scc.c`). `slangc` emits C and your system `cc`
builds the binary.

**Built and maintained by [Dolphlabs](https://dolphlabs.com)** — Dolph
Tech Limited. If slang is useful to you, you can support its development at
[flossafrica.com/m/xlaez](https://flossafrica.com/m/xlaez).

## Documentation

Full documentation site: **<https://slang.dolphlabs.com/>**

Build it locally with `make docs` (dependency-free Python 3) and serve
with `make docs-serve`. The site is generated from this repository --
these README sections, the compiler's own signature tables, and the
`pub` declarations in `stdlib/` -- so it cannot drift from the code.
See [`www/README.md`](www/README.md) for the documentation convention
every slang package follows.

Reading with an agent? Start with `/llms-small.txt`: the whole language
on one page, about 3k tokens, with every example compiled by the test
suite. Every page has a Markdown twin at the same path, `/llms.txt`
indexes the site, `/llms-full.txt` is the whole thing as one document,
and `/api.json` is the machine-readable API index.

## Quick start

Install the compiler, then start a project:

```sh
git clone https://github.com/dolphlabs/slang && cd slang
sudo make install            # /usr/local by default; PREFIX=~/.local works too

slangc new hello
cd hello
slangc main.sl --run         # hello from hello
```

`make install` puts `slangc` in `$(PREFIX)/bin` and the runtime and
standard library in `$(PREFIX)/lib/slang` — both are needed, because
`slangc` splices its runtime C into every program it compiles. Remove it
all with `make uninstall`. `make dist` builds a relocatable tarball with
the same layout, which can be unpacked anywhere and run in place. Every
[release](https://github.com/dolphlabs/slang/releases) has one for Linux
x86_64 and arm64, with their SHA-256 sums. On macOS, build from source.

**Platforms.** CI builds and runs the full test suite on every merge to
`main` on Linux x86_64 and arm64 (GCC). It is developed on macOS, where the
suite is run by hand.

**What to install first.** Building slangc needs `git`, `make` and a C
compiler, and every program you compile needs the C compiler too. `net` over
TLS and `crypto` also need OpenSSL. `httpc` needs OpenSSL, zlib, zstd and
Brotli; `sql` needs SQLite; the lz4 functions in `compress` need lz4. All of
it at once:

```sh
# Debian/Ubuntu
sudo apt install git build-essential libssl-dev libsqlite3-dev \
    zlib1g-dev libzstd-dev libbrotli-dev liblz4-dev

# macOS (its command line tools include git, make, a C compiler, zlib and SQLite)
xcode-select --install
brew install openssl zstd brotli lz4
```

slangc finds OpenSSL itself: `OPENSSL_DIR` if set, then `pkg-config`, then
the standard Homebrew and MacPorts locations, then `brew --prefix`, then the
system headers. If none of those finds it and compilation fails, slangc says
so and suggests the fix, rather than leaving only the compiler's
"openssl/… file not found".

Working on the compiler itself:

```sh
make                 # build ./slangc against this working tree
make test            # compile & run the example programs
make docs            # rebuild the documentation site
```

Tests live in `*_test.sl` files and run with `slangc test` — covered in
the Testing section.

## The golden path: backend services

For backend services, **slang** (`slangc`) pairs with
[**zokor**](https://github.com/dolphlabs/zokor) (framework),
[**zokor_cli**](https://github.com/dolphlabs/zokor_cli) (`zokor` CLI), and
[**slanganalyser**](https://github.com/dolphlabs/slang-analyser) (LSP) as
one cohesive stack — NestJS/Rails developer velocity plus architecture
enforcement, compiled to a single native binary:

```sh
# 1. Install compiler, zokor CLI, and editor LSP
# slangc:   https://github.com/dolphlabs/slang/releases
# zokor:    curl -fsSL https://raw.githubusercontent.com/dolphlabs/zokor_cli/main/install.sh | sh
# lsp:      VS Code/Cursor `dolphlabs.slang-analyser`, or `cargo install --path crates/slanganalyser`

# 2. Scaffold a layered service and iterate with live reloads
zokor newcomp billing --db pg
cd billing
slangc get
zokor watch            # uses fast SLANG_DEV=1 rebuilds

# 3. Grow features, enforce architecture rules, and test
zokor add feature invoices --entity invoice
zokor add route invoices POST /invoices create_invoice
zokor check --json     # verifies layer boundaries, pure domain, config, and zokor.rules
slangc test .

# 4. Ship a standalone native binary
slangc main.sl -o billing
```

`slanganalyser` discovers the workspace from `slang.project` and gives
VS Code, Cursor, Windsurf, and Neovim live diagnostics, completion, hover,
goto-definition, inlay hints, and formatting alongside `zokor check`.

### Starting a project

```sh
slangc new myapp     # creates myapp/ with slang.project, main.sl, .gitignore
slangc new .         # same, in the directory you are already in
```

`slangc new` writes `slang.project` but **not** `slang.lock`. The lock is
derived: `slangc get` generates it from the `pkg` lines in
`slang.project`, and a lock file for a project with no dependencies
records nothing. Cargo and Go draw the same line — `cargo new` writes
`Cargo.toml` and not `Cargo.lock`.

Scaffolding lives in `slangc` rather than a companion tool because the
compiler already owns both formats: it parses `slang.project` and writes
`slang.lock`. A separate tool would have to reimplement a grammar it
does not control.

Look up an API without leaving the terminal:

```sh
slangc bind sqlite3.h --link sqlite3 -o sqlite/sqlite.sl   # declarations from a C header
slangc doc                     # every package this directory can import
slangc doc http                # its exported items, one line each
slangc doc builder.Str         # one item: its comment, and a struct's fields and methods
slangc doc httpc client_post   # the same, as two words
slangc doc http header         # no such item: every item whose name contains
                               # "header" (any case), else whose signature or doc does
```

```
$ slangc doc builder.Str
gc struct Str {
    parts: [str],
    size: int,
}

methods:
  // Appends, and returns the builder so writes chain.
  fn write(self: Str, s: str) -> Str
  ...
```

Packages resolve exactly as `import` does from the current directory: a
local directory, a compiler-provided package, the standard library, then a
`slang.project` pin. An item's documentation is the run of `//` comments
directly above its `pub` declaration, which is also what the documentation
site shows. It exists so an agent can ask for the one signature it needs
instead of reading a page or the package's source.

Compile a slang program:

```sh
./slangc examples/hello/main.sl     # produces ./main
./main                              # run it
```

Useful flags:

| Flag        | Effect                                              |
|-------------|-----------------------------------------------------|
| `-o <name>` | Choose the output binary name                       |
| `--target <t>` | Cross-compile (`linux-amd64`, `linux-arm64`, `darwin-arm64`, `darwin-amd64`, or C triple; `SLANG_TARGET`) |
| `--lib shared\|static` | A C library of the program's `extern fn .. { }` functions, and a header (see [Calling slang from C](#calling-slang-from-c-python-and-go)) |
| `--static`  | Static link (`-static`, for Linux musl targets; `SLANG_STATIC=1`) |
| `--cc <cmd>` | Override C compiler command (e.g. `zig cc`; `SLANG_CC`) |
| `--sysroot <dir>` | Add `-I<dir>/include -L<dir>/lib` for target C libraries (`SLANG_SYSROOT`) |
| `--emit-c`  | Only write the generated C file (no compilation)    |
| `--keep-c`  | Keep the generated C file after compiling           |
| `--run`     | Compile, then run it; exit with the program's own status |
| `--dev`     | Fast unoptimized build for edit-and-rerun (also `SLANG_DEV=1`) |
| `--json`    | Compile errors as JSON lines on stderr (see below)  |
| `get`       | Fetch `slang.project` pins and write `slang.lock`   |

**Compiler errors** name the file and line, the way gcc, Go and rustc do,
and say what to write instead where the compiler can tell:

```
geometry/shapes.sl:4: error: struct 'geometry.Point' has no field 'yy' (did you mean 'y'?)
main.sl:14: error: undefined variable 'summ' (did you mean 'sum'?)
```

One compile reports the first error in every function, not just the
program's first, so three mistakes cost one round rather than three. With
`--json`, each error is one line of JSON on stderr for an editor or an
agent: `{"file":"main.sl","line":14,"severity":"error","message":"..."}`.

Want to see everything at once instead of one feature at a time? See
**[`demo/`](demo/)** — a full server (dice game, guestbook wall, live
dashboard) exercising every tier: `http`/`link`, `net.tls_*`, `json`,
`spawn`/`chan[T]`, `proc` graceful shutdown, local package imports,
and C interop, with a real HTML/CSS/JS frontend. `cd demo && ./run.sh`.

## Language tour

```slang
// variables with inferred types
let x = 10;              // int  (64-bit)
let pi = 3.14;           // float (double); 1e9 and 6.02e23 are floats too
let name = "World";      // str
let ok = true;           // bool

// arithmetic: + - * / %   (int/int is integer division)
// bitwise:    & | ^ ~ << >>   (integers only; see below)

// compound assignment for every binary operator above
let mut_acc = 0;
mut_acc += 5;
mut_acc |= 1 << 3;
xs[i] *= 2;
p.count += 1;
println(x + y);
println(x / 2.0);        // mixing int and float promotes to float

// strings concatenate with + ; numbers/bools convert automatically
println("Hello, " + name + "! " + x);

// string interpolation with ${expr} (any expression allowed)
println("pi doubled is ${pi * 2}");

// escapes: \n \t \r \0 \" \\, \xHH (one raw byte), \uXXXX and \u{H..H}
// (a code point, written as UTF-8); bytes literals take the same ones
println("\x1b[32mgreen\x1b[0m caf\u00e9 \u{1F600}");

// comparisons: == != < <= > >=   (bools: == and != only)   logic: && || !
if x > y && ok {
    println("bigger");
} else if x == y {
    println("equal");
} else {
    println("smaller");
}

// loops
let i = 0;
while i < 5 {
    print(i);
    i = i + 1;
}

for j in 0..5 {        // exclusive range: 0,1,2,3,4
    print(j);
}
for k in 1..=3 {       // inclusive range: 1,2,3
    println("tick ${k}");
}

// switch: one arm runs, chosen by value. Labels are literals of the
// scrutinee's type (int family, bool, str, or enum); several labels
// may share an arm with commas. No fallthrough: arms never run into
// each other. `break` exits the switch, `continue` still targets an
// enclosing loop.
switch code {
  case 200, 201 { println("ok"); }
  case 404 { println("missing"); }
  default { println("other"); }   // optional, except that an enum
                                  // switch without one must cover
                                  // every variant
}

// switch is also an expression: every arm yields one value, all of
// the same type, and `default` is required unless an enum scrutinee
// covers every variant
let label: str = switch code {
  case 200 { "ok" }
  default { "other" }
};

// functions (parameters and return types are annotated)
fn add(a: int, b: int) -> int {
    a + b          // implicit return: last expression is the value
}

fn abs(n: int) -> int {
    guard n >= 0 else {
        return -n; // guard: early exit when the condition fails
    }
    n
}

// void functions just omit the return type
fn shout(msg: str) {
    println(msg + "!!!");
}

// recursion works (functions are forward-declared automatically)
fn fib(n: int) -> int {
    if n < 2 { return n; }
    return fib(n - 1) + fib(n - 2);
}

// function-scoped defer: runs a call or method call LIFO on every return
// or fallthrough (arguments are evaluated eagerly; no blocks/closures,
// and not inside loops or at top level)
fn with_cleanup(tag: str) -> int {
    defer println("cleanup:" + tag);
    if tag == "skip" { return 0; }
    return 1;
}
```

### Built-ins

- `print(expr)` — print a value without a newline
- `println(expr)` — print a value followed by a newline

Both accept any single value of type `int`, any fixed-width integer,
`float`, `f32`, `str`, `bool`, or `bytes` (bytes are written raw, with
no escaping). A float prints as the shortest text that reads back as the
same number: `0.1 + 0.2` is `0.30000000000000004`, `1.0` is `1`,
`500002000000.0` is `500002000000`, `1e21` and up use an exponent, and
an `f32` is as short as an `f32` needs (`0.1`). `to_str`, `inspect` and
`json.encode` write floats the same way; `json.encode` writes NaN and
the infinities as `null`, since JSON has neither.

- `len(x)` — length of a `str`, `bytes`, `[T]`, or map
- `push(xs, v)` / `pop(xs)` — append to / remove the last element of a list
- `has(m, k)` — does map `m` contain key `k`?
- `del(m, k)` — remove key `k` (and its value) from map `m`
- `to_str(x)` — convert any scalar or bytes value to `str`. A `str` is
  NUL-terminated, so a zero byte in bytes becomes U+FFFD (`EF BF BD`)
  rather than ending the string; keep data that may hold zeros as `bytes`
- `inspect(x)` — render any value as a `str` in JavaScript-console
  style: strings double-quoted, lists `[1, 2]`, maps and structs
  `{k: v}`, `opt` as `none` / `some(v)`, `result` as `ok(v)` / `err(e)`,
  enums as bare variant names. Nesting past eight levels prints `...`,
  so cyclic values terminate. Channels, mutexes, functions, and raw
  pointers have no readable form and are a compile error
- `to_bytes(x)` — copy a `str` or a `wire` into new `bytes`
- `to_int(s)` / `to_float(s)` — parse a `str`, returning
  `result[int, str]` / `result[float, str]` (see below)
- `to_le(n)` / `to_be(n)` — integer to 8-byte little/big-endian `bytes`
- `from_le(b)` / `from_be(b)` — 8-byte little/big-endian `bytes` to integer
- `exit(code)` — terminate the process immediately with the given status
- `assert(cond)` / `assert(cond, msg)` — fail if `cond` is false, with
  `msg` (built only when the assertion fails) and the location
- `panic(msg)` — fail unconditionally with `msg` and the location

`assert` and `panic` end the **current task**. In a spawned task, the
message becomes the `err` of its `join_wait`, e.g.
`x must be positive, got -3 at shapes.area:9`; in the main task the program
exits with status 1. On its way out, a panic runs the `defer`red calls of
every function it leaves, innermost function first, as a return would, and
then frees what those functions were holding: every string, list, map,
`own` box, arena and other reference-counted local, and any value built
mid-expression that was not yet in a variable. So a server whose request
tasks sometimes panic does not leak, and a `defer mutex_unlock(..)` still
unlocks. As in Go, a deferred call that panics in turn does not stop the
others from running, and the latest panic's message is the one reported.
In the main task, the defers run before the program exits. `panic`
never returns, so it can be the only thing in
a function that must return a value, and it satisfies `guard`'s requirement
that `else` leave the scope:

```slang
guard let user = find(id) else {
    panic("user " + to_str(id) + " vanished between check and use");
}
```
- `some(v)` / `none` / `ok(v)` / `err(e)` — construct `opt`/`result` values
  (see below)
- `bytes_ptr(b)` — raw `rawptr` to a `bytes` buffer, for passing to
  `extern fn`s (see C interop below)
- `make_chan(n)` / `chan_send(ch, v)` / `chan_recv(ch)` / `chan_close(ch)`
  — construct and use a `chan[T]` (see Concurrency below)
- `make_mutex()` / `mutex_lock(m)` / `mutex_unlock(m)` /
  `mutex_trylock(m)` — construct and use a `mutex` (see Concurrency
  below)
- `join_wait(h)` — wait for a `join[T]` from `spawn f(...)` (see
  Concurrency below)

### Types

| slang type | C type      | Notes                          |
|------------|-------------|--------------------------------|
| `int`      | `long long` | 64-bit signed integer          |
| `float`    | `double`    | IEEE double                    |
| `str`      | `const char *` | NUL-terminated UTF-8 bytes  |
| `bool`     | `bool`      | `true` / `false`               |
| `bytes`    | `sl_bytes *` | binary-safe byte sequence     |
| `i8 i16 i32 i64` | `int8_t` .. `int64_t` | signed fixed-width ints |
| `u8 u16 u32 u64` | `uint8_t` .. `uint64_t` | unsigned fixed-width ints |
| `f32`      | `float`     | IEEE single precision          |
| `[T]`      | `sl_arr *`  | growable array of T            |
| `map[K]V`  | `sl_map *`  | insertion-ordered hash map     |
| struct     | `sl_st_*`   | value record (copied)          |
| `gc struct` | `sl_st_* *` | reference-counted record, on the heap unless the compiler can keep it on the stack |
| `enum`     | `int32_t` or `sl_en_*` | unit variants (`int32_t`) or tagged union with payloads (see below) |
| `opt[T]`   | `sl_opt_*`  | optional value: `some(v)` / `none`, held by value (no allocation) |
| `result[T,E]` | `sl_res_*`  | fallible value: `ok(v)` / `err(e)`, held by value (no allocation) |
| `duration` | `int64_t`   | nanosecond count (see `time`)  |
| `rawptr`   | `void *`    | opaque foreign pointer (C interop) |
| `ptr[T]`   | `T *`       | typed FFI pointer                  |
| `&T`       | `const T *` | shared borrow                      |
| `&mut T`   | `T *`       | unique borrow                      |
| `own T`    | `T *`       | unique heap box (no drop yet)      |
| `gc T`     | `T *`       | traced heap box of a value type    |
| `*T` / `*mut T` | `T *`  | raw pointer; `*p` and `p.field` need `unsafe` |
| `chan[T]`  | `sl_chan *` | bounded thread-safe queue (see Concurrency) |
| `join[T]`  | `sl_join *` | handle for a spawned task's result          |
| `mutex`    | `sl_mutex *` | task-parking lock (see Concurrency)        |
| `fn(A)->R` | `R (*)(A)`  | function value (see Function values)       |

#### Numeric conversion rules

- **Implicit widening** within the integer family: a narrower int may be
  used wherever a strictly wider one is expected (`i32` -> `i64`,
  `u32` -> `u64`, and unsigned into a wider *signed* type). Widening
  toward floats is also implicit (`i32` -> `float`, `f32` -> `float`).
- **Narrowing and sign changes require an explicit cast** with `as`:
  `x as i8`, `n as u32`, `3.9 as i32`. Integer literals that fit the
  target width may initialize/pass without a cast.
- **Wrap on cast/overflow**: casts and arithmetic wrap two's-complement
  style. `(0 as u8) - (1 as u8)` is `255`; `300 as i8` is `44`; a signed
  type's minimum divided by `-1` is the minimum again, remainder `0`.
  Float -> int casts truncate toward zero.
- Mixed-width arithmetic promotes to the wider operand; same-width
  signed/unsigned mixes resolve to the unsigned type (C semantics).

#### Parsing numbers from text

`to_int(s)` and `to_float(s)` are the inverse of `to_str`, and they are
**fallible**, because parsing is:

```slang
let r = to_int(proc.getenv("PORT") ?? "8080");
guard let port = r else |e| {
    log.error("PORT is not a number: " + e);
    exit(2);
}
```

They are strict on purpose. Every one of these is an error, with a
message saying which:

| input | `to_int` | C's `atoi` would give |
|---|---|---|
| `"8080"` | `8080` | 8080 |
| `"abc"` | err: not a base-10 integer | **0** |
| `"80x80"` | err: not a base-10 integer | **80** |
| `""` | err: cannot parse an empty string as int | **0** |
| `"  12"` | err: not a base-10 integer | 12 |
| `"9223372036854775808"` | err: out of range for int | undefined |

Surrounding whitespace, `1_000`, `0x10` and trailing characters are all
rejected. A caller who wants leniency can `strings.trim` first; a caller
who gets leniency they did not ask for cannot undo it. `to_float`
likewise rejects `inf` and `nan`, which `strtod` would accept and which
are almost never what a config value meant.

The error message does not echo the offending input — the caller already
has it, and building that string would mean another allocation on the
failure path.

#### Bitwise operations and integer literals

Binary protocols are most of network programming, so the bit operators
are first-class: `&` `|` `^` `~` `<<` `>>`, on any integer type.

```slang
// an HTTP/2 frame header, straight off the wire
let flen  = (b[0] << 16) | (b[1] << 8) | b[2];
let ftype = b[3];
let flags = b[4];
let sid   = ((b[5] & 0x7f) << 24) | (b[6] << 16) | (b[7] << 8) | b[8];

if flags & 0x01 != 0 { /* END_STREAM */ }
```

Integer literals come in decimal, hex (`0xff`, `0xFF`) and binary
(`0b1010`), and `_` may be used anywhere as a digit separator:
`1_000_000`, `0xff_ff`, `0b1010_1010`.

Float literals have a fraction, an exponent, or both: `3.14`, `1e9`,
`6.02e23`, `1.5E-7`, `2e+3`. An exponent alone makes a float, as in Go
and Rust, so `1e9` is `1000000000.0`, not an `int`. Separators work in
floats too (`1_000.5`). A literal too large for a float (`1e400`) is a
compile error, and so is a nonzero one too small to be anything but 0
(`1e-400`); subnormals such as `4.9e-324` are kept.

A literal too large for `i64` **is a `u64`**, not an overflowing `int`:
`let mask = 18446744073709551615;` gives a `u64` holding that exact
value, and `let x: int = 18446744073709551615;` is a compile error
rather than a surprise. Anything past `u64` is rejected at the point of
writing — `integer literal does not fit in 64 bits`. (Before this,
decimal literals ran through `strtoll`, which saturates: those two
literals and `99999999999999999999999` all silently became
`9223372036854775807`.)

**Precedence follows C exactly**, so an expression lifted from an RFC or
a C reference implementation means the same thing here:

```
||  <  &&  <  |  <  ^  <  &  <  == !=  <  < <= > >=  <  << >>  <  + -  <  * / %  <  unary
```

Three things differ from C, all deliberately:

- **`&` is never ambiguous.** Infix `&` is bitwise AND; the borrow forms
  `&x` / `&mut x` are prefix-only, so the parser can always tell them apart.
- **C's `x & 1 == 1` footgun is a compile error.** C parses that as
  `x & (1 == 1)` and accepts it because `bool` is an `int`; slang rejects
  it with "'&' requires integer operands (got int and bool)". Parenthesize
  what you meant.
- **An out-of-range shift count panics** instead of being undefined
  behaviour. `x << n` where `n` is negative or at least the width of `x`
  reports `shift count out of range at pkg.func:line`, the same way
  division by zero and an out-of-bounds index do — this matters when the
  count came off the network. When the count is a constant already in
  range (`b[0] << 16`, the normal case) the check is compiled out
  entirely, so protocol code pays nothing for it.

**Compound assignment** exists for every one of these: `+= -= *= /= %=`
and `&= |= ^= <<= >>=`. `x op= v` means `x = x op v`, which evaluates the
target twice, so a side-effecting **index** is hoisted into a temporary
first and runs exactly once — `xs[pop(q)] += 1` pops once, not twice.
Only the value being indexed has to be re-nameable: `f()[0] += 1` is a
compile error, since naming `f()` twice would call it twice, and hoisting
it would mutate a copy for a value-type struct. Write that one out.

`>>` follows the operand's signedness: arithmetic (sign-preserving) on a
signed type, logical (zero-filling) on an unsigned one, exactly as in C.
`&` `|` `^` promote to the wider operand; a shift keeps the width of the
value being shifted, so `x << n` never silently widens a narrow `x`
because `n` happens to be an `int`.

#### str

```slang
let s = "héllo";
println(len(s));           // 6: bytes, not characters
for b in s { ... }         // each byte as an int, read in place (no copy)
for i, b in s { ... }      // with its byte index
```

A `str` is immutable, NUL-terminated UTF-8. It cannot hold a zero byte:
`to_str` of bytes writes each one as U+FFFD, so text is never cut short at
one. Keep data that may hold zeros as `bytes`. Indexing (`s[i]`) is not
allowed; loop over the bytes, or use `to_bytes(s)` for random access.

#### bytes

```slang
let b = b"raw\x00bytes";   // binary-safe literal; same escapes as str
println(len(b));           // byte count, not strlen
println(b[0]);             // indexing yields an int (0..255)
b[0] = 65;                 // mutable in place
let head = b[..2];         // slicing: b[a..b], b[..n], b[n..], b[..]
let both = b"ab" + b"cd";  // concatenation
if b == other { ... }      // content equality via ==
for byte in b { ... }      // iterate byte values
for i, byte in b { ... }   // with each one's index
```

`bytes` values carry an explicit length and may contain NULs — safe for
network buffers and binary formats.

A non-empty literal is a fresh copy each time it is evaluated, since it can
be written through `b[i] = v`. An empty `b""` allocates nothing: every
evaluation is the same shared empty value, which no operation can change.

#### Lists `[T]`

```slang
let xs = [10, 20, 30];         // inferred [int]
let empty: [str] = [];         // an empty list needs a type from context
push(xs, 40);                  // grow (amortized O(1))
println(pop(xs));              // shrink from the end
xs[0] = 5;                     // bounds-checked index assignment
for x in xs { println(x); }    // iteration
for i, x in xs { ... }         // with the index
let ys = xs[0..2] + xs[1..];   // slicing + concatenation
let grid = [[1, 2], [3, 4]];   // nested lists
```

Indexing is bounds-checked at runtime; violations abort with a clear
message.

`[]` has no element type of its own, so it takes one from what is
expected of it — the same way `none` does: an annotated `let`, a function
or method parameter, a struct field, a `return`, an assignment,
`ok([])`/`some([])`, `push(grid, [])`, or an element of an outer list.
With nothing expected (`let xs = [];`) it is a compile error.

```slang
fn total(xs: [int]) -> int { return len(xs); }
total([]);                          // [int], from the parameter
let b = Basket { items: [] };       // from the field
```

#### Maps `map[K]V`

```slang
let scores: map[str]int = {"alice": 90, "bob": 85};
scores["carol"] = 78;          // insert or overwrite
println(scores["alice"]);      // lookup (missing key = runtime error)
println(len(scores));          // entry count
if has(scores, "dave") { ... } // membership test (no error)
del(scores, "bob");            // removal

let empty: map[int]str = {};   // an empty map needs a type from context
for k, v in scores {           // iteration in insertion order
    println(k + ": " + to_str(v));
}
```

Keys may be any integer type, `str`, `bool`, or `enum`; values may be any type,
including structs and lists. Backed by an open-addressing hash table
(FNV-1a) that keeps entries in insertion order and grows automatically
at 75% load. `del` moves the entries after the removed one back along
their probe run (backward-shift deletion, no tombstones), so every other
key stays reachable and the table never fills with dead slots. A key
deleted and inserted again goes to the end of the iteration order. `del`
takes time linear in the map's size, since it keeps that order.

`println` only prints scalars — a list or map passed to it is a compile
error. `inspect(x)` renders any value as a `str` in the style of a
JavaScript console, so composite data can be logged, asserted on, or
embedded in messages:

```slang
println(inspect([1, 2, 3]));              // [1, 2, 3]
println(inspect({"name": "ada"}));        // {"name": "ada"}
println(inspect(Point { x: 1, y: 2 }));   // {x: 1, y: 2}
println(inspect(some(7)));                // some(7), none for the empty case
println(inspect(Color.Red));              // Red — enums print bare
```

Strings render double-quoted with escapes (`"a\"b"`), so text never
reads as a number and emptiness is visible (`""`). `bytes` render as
quoted base64, and faults name themselves (`fault("timeout")`).

#### Structs

```slang
struct Point {
    x: int,
    y: int,
}

impl Point {
    fn sum(self: Point) -> int {
        return self.x + self.y;
    }

    fn moved(self: Point, dx: int, dy: int) -> Point {
        return Point { x: self.x + dx, y: self.y + dy };
    }
}

let p = Point { x: 3, y: 4 };
println(p.sum());        // method call; self passed implicitly
p.x = 10;                // field mutation
let q = p.moved(1, 2);   // methods can build and return structs

struct Rect {
    tl: Point,
    br: Point,
}
let r = Rect { tl: Point { x: 0, y: 0 }, br: Point { x: 4, y: 5 } };
println(r.tl.y);         // nested field chains
r.br.x = 6;

let pts: [Point] = [p, q];  // structs compose with lists & maps
push(pts, r.tl);
```

Struct literals must supply every field exactly once, with types
checked. Trailing commas are allowed in struct, list, and map literals, calls,
function parameters, type and lifetime parameter/argument lists, `result[T, E,]`,
declarations, and `switch` `case` value lists. A struct may be declared after one that holds it by value. Methods live in top-level `impl Name { ... }` blocks; mark a
method `pub fn` to export it to importing packages. A method's name
belongs to its struct: it may match a package-level function or another
struct's method (`impl Client { fn get }` beside `fn get`), and a bare
call `get(x)` always means the function. Structs are
values: assignment copies, including any `str` / list / map /
`opt` / `result` / `gc struct` fields (shallow — the heap objects
are shared). Use `gc struct` when the record itself should be a
shared heap object.

The `gc` in `gc struct` (and in `gc T`, a heap box around a value) is
older than slang's current memory model: it dates from when the heap was
managed by a tracing garbage collector. The name stays because what it
marks has not changed: a value that lives on the heap and is shared by
reference, where a plain `struct` is copied. What manages that heap is now
reference counting, with cycle collectors for the reference loops counting
alone cannot free, whether one task holds them or several share them. The
program is never stopped for a collection.

A reference into a `gc struct` borrows the variable that names it, since
that variable is what keeps the object: while the reference is in use, the
variable cannot be stored to, lent as `&mut` or go out of scope. Where
other code could replace the object, as with a field of another `gc struct`
or an element of a list, or where nothing names it, the compiler asks for a
variable first:

```slang
gc struct Kid { v: Point }
gc struct Hub { p: Point, kid: Kid }

let r = &h.p;        // h cannot be stored to while r is in use
let k = h.kid;       // let r = &h.kid.v; is an error: h.kid may be replaced
let q = &k.v;        // k keeps this one, whatever happens to h.kid
```

Passing `&h.kid.v` straight to a function needs no variable: the call keeps
the object for as long as it runs.

A method can be called on any expression, not only on a variable, so calls
chain: `p.moved(1, 2).sum()`, `make().sum()`, `points[0].sum()`,
`scores["ann"].sum()`, `line.tl.sum()`. The receiver is evaluated exactly once,
before the arguments, which run left to right. Two things are not allowed on
such a receiver, and both say what to do instead: a method that returns a
reference (`fn get(self: &Bag) -> &int`) — the reference would have no owner,
so bind the receiver to a variable first — and the `arena`, `link` and `trip`
methods (`a.alloc(..)`, `conn.send(..)`, `t.pull()`), which are only callable on
a variable.

`own T` is uniquely owned: assignment and passing **move**, and
use-after-move is a compile error. A moved binding can be reinitialized.
`own` is freed when its binding goes out of scope unless it was moved.

#### Generic structs

A struct can take type parameters, written in brackets like the built-in
`opt[T]` and `map[K]V`:

```slang
struct Box[T] {
    v: T,
}

struct Pair[K, V] {
    k: K,
    v: V,
}

gc struct Node[T] {
    val: T,
    next: opt[Node[T]],      // a list: recursion goes through opt
}

let a = Box { v: 41 };                      // T inferred from the field: Box[int]
let b: Box[str] = Box[str] { v: "hi" };     // or written out
let p = Pair { k: 1, v: Point { x: 3, y: 4 } };
let n = Box { v: Box { v: 7 } };            // Box[Box[int]]

fn unwrap(b: Box[int]) -> int { return b.v; }
```

`Box[int]` is an ordinary struct that the compiler writes out the first
time the program names it, so it costs exactly what a hand-written `IntBox`
does: the same layout, the same C, no boxing and no runtime type
information. Two instances of one template are two different types
(`Box[int]` is not `Box[str]`), and instances work anywhere a type does,
including inside `[T]`, `map`, `opt`, `result`, `chan`, `fn` types,
`json.encode` / `json.decode` (of a `struct` or `gc struct`), and across packages
(`stash.Stack[Thing]`, where `Thing` is the importing package's own type).

A literal infers its arguments from its fields, so it needs at least one
field whose value fixes each parameter. `Box { v: none }` or
`Bag { items: [] }` cannot say what `T` is; write `Box[int] { v: none }`.
Type arguments are never written at a call site or on a literal's name
unless the inference has nothing to go on.

Each instance is checked when it is made, with the arguments in place: a
parameter is unconstrained, and what a field can do with it is decided by
the type it turns out to be. An error inside a template therefore names the
instance and where it was asked for
(`... (in main.Keyed[float], requested at line 9)`), and a template nobody
instantiates is not checked at all.

A generic struct has methods like any other, in an `impl` block that
declares the parameters:

```slang
impl Box[T] {
    fn get(self: Box[T]) -> T {
        return self.v;
    }

    pub fn apply(self: Box[T], f: fn(T) -> T) -> Box[T] {
        return Box[T] { v: f(self.v) };
    }

    fn doubled(self: Box[T]) -> int {
        return self.v * 2;       // only ever asked for on a Box of numbers
    }
}

println(Box { v: 21 }.doubled());        // 42
println(Box { v: "hi" }.get());          // "hi" -- doubled is never checked here
```

The `impl` block may name its parameters whatever it likes (`impl Pair[A, B]`
for `struct Pair[K, V]`); they match by position. `pub fn` exports a method,
as it does elsewhere.

**A method is checked when an instance asks for it**, not when it is
declared. `doubled` above multiplies, which `Box[str]` cannot do — and that
is fine, because nothing calls `doubled` on a `Box[str]`. This is what makes
unbounded type parameters usable without interfaces, and it is why an error
in a method body names the instance and the line that asked for it:

```
main.sl:5: error: unsupported operand types for '*': str and int (in main.Box[str].doubled, requested at line 9)
```

Not yet supported, and each says so when used: lifetime parameters on a
generic struct or on one of its methods, and a generic method's own extra
parameters (`fn map[U](self: Box[T]) -> Box[U]`).

#### Generic functions

A plain function can take type parameters too. There is no `first[int](xs)`
at a call site — a type argument is only ever written in a type position —
so every one is inferred, by unifying each parameter's declared type against
the argument's actual type:

```slang
fn first[T](xs: [T]) -> T {
    return xs[0];
}

fn choose_second[A, B](a: A, b: B) -> B {
    return b;
}

println(first([1, 2, 3]));            // 1, T = int
println(first(["a", "b", "c"]));      // "a" -- a different instance, T = str
println(choose_second(1, "two"));     // "two"
```

Unification walks through containers, not just a bare parameter, so `T` is
found inside `[T]`, `Box[T]`, `opt[T]` and the rest exactly where it sits:

```slang
struct Box[T] {
    v: T,
}
fn unbox[T](b: Box[T]) -> T {
    return b.v;
}
fn zip_first[A, B](pairs: [Box[A]], extra: B) -> A {
    return pairs[0].v;
}
```

A type parameter that only the return type mentions cannot be found in any
argument, so it is inferred from the expected type instead, the same
mechanism `none` and `[]` already use — which means it only reaches a
return type shaped like `opt[T]` / `result` / `[T]` / `chan` / `join`:

```slang
fn empty_of[T]() -> [T] {
    return [];
}
let xs: [int] = empty_of();           // T = int, from the let's type
```

A parameter only a scalar or struct return type mentions has nothing to
infer it from; write a plain function that calls the generic one with a
concrete type argument, and use that instead.

Each combination of argument types is its own instance, checked the first
time the program calls it that way — same rule as a generic struct's
methods, including the instantiation note on an error inside one. A generic
function can call another, including itself, and two instances of one
template used in the same expression do not share type parameters
(`first([identity(1), identity(2)]) + first([identity(3)])` is two separate
`identity` instances and two separate `first` instances).

`spawn` takes a generic function like any other call — the arguments fix
the type parameters first, and what is spawned is the one instance they
resolve to:

```slang
fn handle[T](conn: T, id: int) { ... }

spawn handle(conn, 1);           // spawns handle[Conn], not a template
```

A spawn has no annotated `let` to infer from, so a parameter only the
return type mentions cannot be resolved there, and says so.

A generic function is not one function until its types are chosen, so it
can be named as a value only where a concrete `fn` type is expected — a
typed parameter, an annotated `let`, a `return`, a struct field. Its type
parameters are unified with that type's, as a call unifies them with its
arguments, and the value is that one instance:

```slang
fn ident[T](x: T) -> T { return x; }
fn apply(f: fn(int) -> int, v: int) -> int { return f(v); }
fn twice[T](x: T, f: fn(T) -> T) -> T { return f(f(x)); }

println(apply(ident, 5));             // ident[int]
let g: fn(str) -> str = ident;        // ident[str]
println(twice("x", ident));           // T = str from "x", then ident[str]
```

Handed to another generic function, it waits for the other arguments to fix
the parameter's type; it cannot supply a type parameter itself
(`map_it[A, B](x: A, f: fn(A) -> B)` called with `ident` has nothing to
give `B`). `let f = ident;`, with no type to take, is refused.

Not yet supported: `extern fn` cannot be generic, and neither can it declare
lifetime parameters. `spawn` does not take a method, generic or not.

#### Enums

A closed, `i32`-backed set of named constants:

```slang
enum Status {
    Pending,
    Paid,
    Shipped,
    Delivered,
    Cancelled,
}

// explicit values are allowed per variant; unwritten ones auto-increment
// from the previous one (0-based). Duplicate variant names and duplicate
// explicit values within one enum are both compile errors.
enum PgType {
    Bool = 16,
    Bytea = 17,
    Int8 = 20,
}

let s: Status = Status.Paid;      // Type.Variant access
println(s == Status.Paid);        // true -- == is only defined between
                                   // the same enum type (no <, <=, >, >=)
println(s);                       // "Paid" -- to_str/println/+ all render
                                   // the exact declared variant name
println(s as i32);                // 1 -- enum -> its backing i32 is a
                                   // safe, total `as` cast (one direction
                                   // only: not every int is a valid variant,
                                   // so int -> enum goes through from_int
                                   // below instead, which can fail)

// fallible, like to_int(s): a result, not a silent wrap
let r: result[Status, str] = Status.from_int(2);
guard let s2 = r else |e| {
    log.error("bad status: " + e);      // "2 is not a valid Status" (approx)
    return;
}
let r2: result[Status, str] = Status.from_str("Shipped");
```

An enum works as a struct field and as a `map[K]V` key (alongside
integers, `str` and `bool`), and `json.encode`/`json.decode` support it
as a field type, on the wire as the exact variant name string:

```slang
import "json";

gc struct Order { id: int, status: Status }
let o = Order{ id: 1, status: Status.Shipped };
json.encode(o);   // {"id":1,"status":"Shipped"}

let counts: map[Status]int = {};
counts[Status.Paid] = 3;
```

An exported enum is usable from another package, variants and all:

```slang
// orders/orders.sl
pub enum Status { Pending, Paid, Shipped }

// main.sl
import "orders";
let o = orders.Order{ id: 1, status: orders.Status.Paid };
println(o.status == orders.Status.Paid);
let r: result[orders.Status, str] = orders.Status.from_str("Shipped");
```

An enum without `pub` is private to its package, like any other type.

There is no per-variant wire label yet (`to_str`/JSON always use the
declared name as written) and no explicit backing-width syntax
(`enum Name: i64 { ... }`).

#### Tagged enums (variants with payloads)

Variants may also carry typed payload values (`Variant(T1, T2)`). An enum
with any payload variant is a tagged union by value (`tag` + payload); destructure
it with `switch`, which checks exhaustiveness unless `default` is present:

```slang
enum Shape {
    Point,
    Circle(float),
    Rect(float, float),
    Label(str),
}

fn describe(s: Shape) -> str {
    return switch s {
        case Shape.Point { "point" }
        case Shape.Circle(r) { "circle r=${r}" }
        case Shape.Rect(w, _) { "rect w=${w}" }   // '_' ignores a field
        case Shape.Label(text) { text }
    };
}

let s = Shape.Rect(3.0, 4.0);
println(describe(s));   // rect w=3
println(inspect(s));    // Rect(3, 4)
```

Rules for tagged enums:
- Explicit `= N` ordinals, `==`/`!=`, `as i32`, `from_int`/`from_str`, `to_str`/direct `println`, `map` keys, and direct `json.encode`/`json.decode` apply only to unit-only enums (convert tagged enums via `switch`).
- Payload types must be copyable values (no `own`, `&`, `&mut`, `arena`, `link`, or `void`). For recursive variants, wrap the cycle in a `gc struct`.
- Branching on one uses `switch`, which checks exhaustiveness: a `switch` without a `default` arm must cover every variant and bind or ignore (`_`) every payload field.

#### Option / Result

```slang
fn div10(n: int) -> opt[int] {
    if n % 10 == 0 { return some(n / 10); }
    return none;
}

fn parse_small(s: str) -> result[i32, str] {
    if s == "big" { return err("value too large"); }
    return ok(7);
}

// guard let unwraps the happy path and binds it for the rest of the
// block. The else branch must leave the scope -- return, break,
// continue, exit(..), panic(..), or a call to a function that never
// returns -- since the bound name has no value to fall back to; the
// compiler rejects one that can fall through. `else |e|` binds the
// error value for `result[T, E]` so failures stay visible (the older
// `else let e = err_of(r)` form is still accepted for compatibility).
fn safe_div(n: int) -> int {
    guard let v = div10(n) else {
        return -1;
    }
    return v;
}

fn load_config(path: str) -> str {
    let r: result[str, str] = read_file(path);
    guard let body = r else |e| {
        log.warn("config load failed: " + e);
        return "";
    }
    return body;
}

// if let handles both outcomes and carries on: each binding lives only
// in its own branch, and either branch may fall through
if let v = div10(40) {
    println(v);                        // 4
} else {
    println("not a multiple of ten");
}
let pr = parse_small("big");
if let n = pr {
    println(n);
} else |e| {
    println("rejected: " + e);         // rejected: value too large
}

// ?? recovers from none / err with a fallback value
println(div10(41) ?? -1);              // -1 (none)
println(parse_small("big") ?? -1);     // -1 (err)

// `fault` is the closed 5-kind network/runtime failure enum:
// fault_timeout / fault_reset / fault_closed / fault_io / fault_refused.
// `==` and `fault_kind` only see the kind. `fault_op` and `fault_code`
// carry context: the op name ("recv", "connect", "dial", ...) and the
// errno value (0 when none applies). `to_str` / `+` / `println` render
// the full "op detail (code N)" form, so failures stay debuggable.
let f = fault_io();
println(fault_kind(f));                // 4
println(fault_op(f));                  // "" (hand-built, no op)
println(fault_code(f));                // 0

// bare 'none' / 'err(...)' need an annotated binding to infer their
// other type parameter
let nothing: opt[str] = none;
let bad: result[str, str] = err("boom");
```

A guard's else may end in a helper of your own, such as a `die(msg)` that
prints and calls `exit`: the compiler works out that a function never
returns when it has no `return` and every path ends in `exit`, `panic`, or
another such function, across packages. It only counts a plain call by
name, so a function value or method is never assumed to diverge; end
that else with an explicit `return` instead.

Panics (out-of-bounds index, division by zero, `err_of` on ok, missing
map key) carry `pkg.func:line`: `list index out of bounds at
main.foo:12`. A panicking `spawn`ed task reports through stderr and its
`join_wait` surfaces the same string as `err`, so failures stay visible
across task boundaries. A crash below the language (a segfault or bus
error in C interop, or a task overflowing its stack) prints one line,
`slang: fatal SIGSEGV at address 0x..., pc 0x... (image+0x...)`, naming a
stack overflow when that is what it was, and the process then dies of the
same signal: the exit status and any core dump are unchanged. The image
offset, printed when the fault is in the program's own code, names the
function after the fact: `addr2line -fe prog 0x...` on Linux, `atos -o
prog -l 0x100000000 <0x100000000 + offset>` on macOS.

`opt[T]` and `result[T, E]` are monomorphized per distinct type
argument (one C struct per instantiation actually used). Constructing
`none`/`err(...)` without enough context to infer the missing type
parameter is a compile error.

#### Error model: `opt` vs `result` vs `fault`

- `opt[T]` — the value may legitimately be absent (`none`). Lookup
  misses, optional config, end of a drained channel. Absence is not
  failure; `??` supplies the default.
- `result[T, E]` — the operation can fail with a *descriptive* error
  (`err(e)`). Parsing, validation, anything where the caller needs to
  know *why*. `E` is usually `str`; `guard let x = r else |e|`
  (or `else let e = err_of(r)`) keeps the reason visible.
- `fault` — the operation hit the *environment*: timeout, reset,
  closed connection, refused dial, IO error. A closed 5-kind enum
  (`fault_timeout` / `fault_reset` / `fault_closed` / `fault_io` /
  `fault_refused`), comparable with `==` and convertible with
  `to_str` / `+`. Use it when the failure is about the world, not
  the data.

Rule of thumb: absent data is `opt`, bad data is `result[_, str]`,
bad world is `result[_, fault]`. Never collapse a descriptive `str`
error into a bare `fault_io()` at a boundary — that is where
debuggability goes to die (see `http.read` below).

### Function values

A `fn` type holds a function. `fn(A, B) -> R` for one that returns a
value, `fn(A)` for one that returns nothing:

```slang
fn double(x: int) -> int { return x * 2; }
fn triple(x: int) -> int { return x * 3; }

let f: fn(int) -> int = double;   // annotated
let g = triple;                   // or inferred from the function
println(f(21));                   // 42
```

They work as parameters, return values, struct fields, list and map
elements — which is what makes a dispatch table possible instead of a
chain of string comparisons (`demo/samplex/server.sl` routes this way):

```slang
gc struct Route {
    method: str,
    path: str,
    handler: fn(State, http.Request, int) -> http.Response,
}

let routes: [Route] = [
    Route { method: "GET",  path: "/api/tasks", handler: list_tasks },
    Route { method: "POST", path: "/api/tasks", handler: create_task },
];

for i in 0..len(routes) {
    if routes[i].method == req.method && routes[i].path == req.path {
        return routes[i].handler(st, req, -1);
    }
}
```

Anything holding a function value is callable directly —
`routes[i].handler(...)`, `by_name["parse"](...)`, `pick(true)(4)`.

**These are not closures, and that is the point.** A function value
always names a top-level function; nothing is captured. There is no
environment to allocate, count, or reason about, so a `fn` value is
exactly a C function pointer — it names code, never the heap, and
reference counting ignores it entirely. Anything a handler needs is passed to
it, which is the same rule `spawn` already follows.

Two consequences worth knowing:

- **Methods cannot be used as function values.** A method takes a
  receiver the type does not name, so `fn(Counter) -> int` would be a
  lie about its arity. Wrap it in a plain function.
- **A binding shadows a function of the same name.** `let scale = ...`
  in scope means `scale` refers to the binding, never to `fn scale`.

`spawn` takes a function value too — `spawn handlers[i](job);` — see
Concurrency below.

## Standard packages

`time`, `net`, `json`, `proc`, `fs`, `log`, `crypto`, `sql`, `regex`,
`os`, `io`, `strings`, `encoding`, `compress`, `math`, `math/vec` and `c` (see C interop) are compiler-provided native packages — no source files, just
`import "time";` / `import "net";` / `import "json";` / `import "proc";`
/ `import "fs";` / `import "log";` / `import "crypto";` / `import "sql";`
/ `import "regex";` / `import "io";` / `import "encoding";` like any other package.

`http`, `httpc`, `http2`, `pg`, `flags`, `builder`, `byteutil`, `sort`, `math/stats`, `math/numtheory`, `math/big`, `s3`, `sigv4` and `x509` are slang-source stdlib packages under `stdlib/`.
`http`, `httpc`, `http2`, `pg`, `flags`, `builder`, `byteutil`, `sort`, `math/stats`, `math/numtheory`, `math/finance`, `s3`, `sigv4` and `x509` are slang-source stdlib packages under `stdlib/`.
`http`, `httpc`, `http2`, `pg`, `flags`, `builder`, `byteutil`, `sort`, `math/stats`, `math/numtheory`, `math/interp`, `s3`, `sigv4` and `x509` are slang-source stdlib packages under `stdlib/`.
`http`, `httpc`, `http2`, `pg`, `flags`, `builder`, `byteutil`, `sort`, `math/stats`, `math/numtheory`, `math/geo`, `s3`, `sigv4` and `x509` are slang-source stdlib packages under `stdlib/`.
`http`, `httpc`, `http2`, `pg`, `flags`, `builder`, `byteutil`, `sort`, `math/stats`, `math/numtheory`, `math/optimize`, `s3`, `sigv4` and `x509` are slang-source stdlib packages under `stdlib/`.
`http`, `httpc`, `http2`, `pg`, `flags`, `builder`, `byteutil`, `sort`, `math/stats`, `math/numtheory`, `math/shard`, `s3`, `sigv4` and `x509` are slang-source stdlib packages under `stdlib/`.
`http`, `httpc`, `http2`, `pg`, `flags`, `builder`, `byteutil`, `sort`, `math/stats`, `math/numtheory`, `math/sketch`, `s3`, `sigv4` and `x509` are slang-source stdlib packages under `stdlib/`.
`import "http"` / `import "byteutil"` resolve to a local directory first,
then a native package, then `stdlib/<path>` (`SLANG_STDLIB` or the
compiler's `SLANG_STDLIB_DIR`).

#### `time`

```slang
import "time";

let t0 = time.mono();     // monotonic clock; a `duration` (int64 ns)
time.sleep(20000000);     // sleep for a duration (ns)
let elapsed = time.mono() - t0;   // duration arithmetic
let deadline = time.mono() + 5000000;  // timeout math for net calls

let wall = time.wall();   // unix epoch time in nanoseconds
let d = time.http_date(); // "Tue, 13 Oct 2026 09:30:15 GMT", the current second
```

`time.put_http_date(w, off)` writes the same 29 bytes into a `wire` and
returns `off + 29` (with a zero-length wire it only counts): what `http`
uses for `Date`. For dates other than now, use `timez`.

#### `timez`

Calendar time, written in slang on top of the native `time` clock:
instants, dates, durations, text formats, time zones, test clocks and
cron. Import `"timez"`.

```slang
import "timez";

let t = timez.now();                               // a Time: an instant, UTC
println(t.rfc3339());                              // 2026-10-13T09:30:15Z
println(t.rfc3339_milli());                        // 2026-10-13T09:30:15.000Z (toISOString)
println(t.http_date());                            // Tue, 13 Oct 2026 09:30:15 GMT
println(t.format("%A %e %B %Y, %H:%M"));          // Tuesday 13 October 2026, 09:30

let r = timez.parse_rfc3339("2026-10-13T11:30:15+02:00");   // offsets applied
let due = t.date().add_months(1);                  // Jan 31 + 1 month = Feb 28/29
let ttl = timez.parse_duration("1h30m") ?? 0;      // nanoseconds; "7d" works too
println(timez.relative(t.add(-3 * timez.MINUTE), t));  // 3 minutes ago

guard let berlin = timez.load_zone("Europe/Berlin") else |e| { println(e); exit(1); }   // the system's tz database
println(t.in_zone(berlin).format("%H:%M %Z"));     // 11:30 CEST

guard let cron = timez.parse_cron("*/15 9-17 * * MON-FRI") else |e| { println(e); exit(1); }
let next = cron.next_after(t, berlin);             // opt[Time], DST-aware
```

**Values.**
- **`Time`** is Unix seconds plus nanoseconds, so it spans 0001-01-01 to
  9999-12-31 and beyond. 64-bit nanoseconds stop at 1677-2262.
- **`Date`** is a calendar day: birthdays, due dates, report days.
- **Durations** are `int` nanoseconds, the unit `time.sleep` and deadlines
  take. Constants run from `NANOSECOND` to `HOUR` and `DAY` (24 hours).
- **The calendar** is proleptic Gregorian, with no leap seconds.

**Calendar.**
- Fields: `year()` to `nanosecond()`, `weekday()`, `year_day()`,
  `iso_week()`, `is_leap_year`, `days_in_month`.
- Arithmetic: `add(d)`, `sub(t)`, and `add_days`, `add_months` and
  `add_years`, which clamp to the end of the month.
- Rounding and periods: `truncate(d)`, `round(d)`, and `start_of_*` and
  `end_of_*` for minute, hour, day, week (Monday), month and year.
- Comparing: `before`, `after`, `equal`, `compare`, `min`, `max`.
- Dates: `days_until`, and `years_until`, which counts an age by whether
  the anniversary has passed.

**Text.**
- `rfc3339`, `rfc3339_milli`, `rfc3339_nano` and `rfc3339_at(offset)`.
- `parse_rfc3339` is strict: it refuses a timestamp with no offset,
  because one without names no instant.
- `parse_date`.
- `http_date`, and `parse_http_date` for all three forms RFC 9110 has
  recipients accept.
- `rfc2822` and `parse_rfc2822`.
- `format(layout)`: `strftime` directives, locale-free.
- `parse_duration` and `format_duration`, Go's format plus `d`.
- `relative`.

**Time zones.**
- **Loading.** `load_zone(name)` reads the IANA database, from `$ZONEINFO`
  or `/usr/share/zoneinfo`. It follows each file's POSIX-TZ rule past its
  last transition, and refuses names that could reach other files. A
  missing database is an error that says how to install it, never a
  silent UTC. `fixed_zone(name, offset)` gives a zone at a fixed offset.
- **Reading.** `t.in_zone(z)` gives a `ZonedTime`: local fields, `abbrev`,
  `is_dst`, `rfc3339` with the offset, and `format` with real `%z` and `%Z`.
- **Local arithmetic.** `add_days`, `add_months` and `start_of_day` work in
  local wall time, so a day across a DST change is 23 or 25 hours.
- **Wall time to instant.** `zoned(z, y, m, d, h, mi, s, how)` converts a
  local wall time to an instant. `how` decides the skipped and repeated
  hours: `COMPATIBLE` moves forward through a gap and takes the earlier of
  an overlap, as Temporal and java.time do. The others are `EARLIER`,
  `LATER` and `REJECT`.

**Operations.**
- `system_clock()` / `fixed_clock(t)`: a `Clock` to pass in state, so
  tests `advance` and `set` the time instead of sleeping.
- `start_stopwatch()`, which measures on the monotonic clock.
- `interval(a, b)`: half-open, with `contains`, `overlaps` and
  `intersection`.
- `deadline(t)` gives the `until` that socket and channel calls take.
- **`parse_cron`:** five fields, names, steps and `@daily` macros. When
  both day fields are set, a day matches either (Vixie). `next_after(t,
  zone)` evaluates in the zone's wall time: a run in a skipped hour
  happens when the clock reaches it, and a repeated hour runs once.


**In JSON and Postgres.** A `timez.Time` field of a struct is written by
`json.encode` as an RFC 3339 string and read back by `json.decode` (see
`json`). `pg.arg_time(t)` binds one for a `timestamptz` parameter and
`pg.get_time(rows, r, c)` reads one out; `pg.timestamp_rfc3339(cell,
has_tz)` turns Postgres's own timestamp text into RFC 3339.

#### `net`

TCP listener/dialer built on `bytes` and fixed-width ints; every
fallible call returns a `result[_, str]` unwrapped with `guard let`.

```slang
import "net";

let lr: result[i32, str] = net.listen(8080);   // 0 = ephemeral port
guard let lfd = lr else { exit(1); }

let pr: result[i32, str] = net.port(lfd);      // assigned port number

let ar: result[i32, str] = net.accept(lfd);    // blocks until a peer connects
guard let cfd = ar else { exit(1); }

net.send(cfd, b"hello");
let rr: result[bytes, str] = net.recv(cfd, 4096);
let data: bytes = rr ?? b"";

net.nonblock(cfd);                              // switch to non-blocking mode
let wr: result[bytes, str] = net.recv(cfd, 16); // "would block" err if idle
net.close(cfd);
```


`net.idle_alive(fd) -> bool` and `net.tls_idle_alive(ssl) -> bool`
report whether an IDLE connection is still reusable: true only when the
peer has neither closed nor sent anything. One non-blocking `MSG_PEEK`,
nothing consumed; the TLS form is also false when OpenSSL holds
decrypted-but-unread bytes. They exist for connection pools, and they
are a primitive rather than a `recv_until` with an expired deadline
because `recv_until` checks its deadline *before* touching the socket —
it would report every dead connection as alive.

##### Deadlines

`net.recv` and `net.send` wait for as long as the peer takes, which on
a public listener is indefinitely: a client that connects and then
neither sends nor reads parks the serving task on the reactor forever,
holding its stack and its GC roots. That is slowloris, and the defence
is `recv_until` / `send_until`, which take an `until` — an absolute
monotonic instant, not a duration:

```slang
import "net";
import "time";

let deadline = until_of(time.mono() + 5000000000);   // 5s from now
guard let data = net.recv_until(cfd, 4096, deadline) else |e| {
    if e == "timeout" { net.close(cfd); return; }    // peer went quiet
    log.error("recv: " + e);                         // peer broke
    return;
}
```

`"timeout"` is a reserved error string: it means the deadline passed.
`"closed"` is the other: another task called `net.close` on this fd
while this call was parked on it. Those are the only error texts these
calls invent rather than take from the OS. Every other error is
`strerror`/OpenSSL text as before.

One asymmetry worth knowing: a `send_until` that times out **has
already written some bytes**, and `result[i32, str]` has no room to
report both "timed out" and "wrote this much". A `"timeout"` from
`send_until` therefore means the stream is at an unknown offset and the
connection must be closed, not retried. For a framed protocol that is
the right contract regardless — a half-written frame is unrecoverable.

An `until` is opaque: it cannot be compared or turned back into a
number, so code that holds two deadlines combines them with
`until_min(a, b)`, the earlier of the two (`until_never()` is later than
any instant). That is how a call gives up at its own timeout or the
caller's deadline, whichever comes first:

```slang
let attempt = until_min(deadline, until_of(time.mono() + 1000000000));
let rr = net.recv_until(cfd, 4096, attempt);   // 1s, or less if deadline is sooner
```

`until_hit(u)` says whether `u` has passed (never for `until_never()`).

`net.tls_recv_until` / `net.tls_send_until` are the same thing over
TLS, with the same reserved string. The `link` API takes an `until` on
`accept`/`send`/`recv` already.

`net.dial_until(host, port, deadline)` bounds connecting: the DNS lookup
and the TCP connect together. Standard dials resolve `AAAA` and `A`
concurrently over non-blocking UDP/TCP sockets parked on the reactor
(with `/etc/resolv.conf`, `/etc/hosts`, `localhost` loopback per RFC 6761,
search domains/`ndots`, CNAME following, and a shared TTL + RFC 2308
negative cache), so a deadline passing cancels the lookup cleanly instead
of abandoning work on a resolver thread. `/etc/hosts` misses and OS-scoped
cases (`.local` mDNS, custom `nsswitch.conf` backends, macOS
`/etc/resolver/*`, missing resolv.conf nameservers, or `SLANG_NET_DNS=os`)
fall back to the lazy OS resolver thread. `SLANG_DNS_STAT=1` prints
lookup/cache/Happy Eyeballs counts on exit.

`net.dial`, `net.dial_until`, `net.tls_dial`, `net.tls_dial_until` and
`link_dial` race IPv6 and IPv4 using Happy Eyeballs (RFC 8305): when
`A` resolves before `AAAA`, connects wait at most 50 ms for `AAAA`, then
addresses are tried alternating families with a 250 ms stagger between
attempts. The first to connect wins and the rest are closed, so a slow
AAAA or broken IPv6 route never stalls a dial for a full timeout. An IP
literal, IPv4 or IPv6, skips DNS completely.

##### DNS SRV and TXT lookups

Atlas connection strings use DNS SRV and TXT records. `net.lookup_srv_until`
and `net.lookup_txt_until` expose those records without blocking a slang
worker; each lookup takes an absolute `until` deadline:

```slang
import "net";
import "time";
let deadline = until_of(time.mono() + 5000000000);
guard let records = net.lookup_srv_until("_mongodb._tcp.cluster.example", deadline) else |e| { println(e); exit(1); }
// Each SRV item is "priority:weight:port:target".

guard let options = net.lookup_txt_until("cluster.example", deadline) else |e| { println(e); exit(1); }
// Each TXT item is one record with its DNS character-strings concatenated.
```

An empty TXT list means the domain has no TXT defaults. SRV targets retain
priority and weight so a client can apply its own ordering policy. The
resolver checks the response question and each returned record owner, rejects
malformed names and oversized or truncated answers, and returns `"timeout"`
when the deadline expires. At most 64 SRV/TXT lookups may be outstanding per
process, bounding their answer buffers to about 4 MiB; excess calls return
`"DNS resolver request limit reached"`. The C resolver library is
linked only by programs that call either record lookup; ordinary `net`
programs keep their existing link dependencies.

##### Unix-domain sockets

`net.dial_unix(path, deadline)` connects to a Unix-domain stream socket
and `net.listen_unix(path)` listens on one (accept with `net.accept`).
The fds work with every fd-based call — `send`/`recv` and their `_until`
forms, `close`, `idle_alive`. `listen_unix` refuses a path that already
exists rather than deleting it, since the file may belong to a server
that is still running; remove a stale one with `os.remove` first. A path
longer than the platform allows (104 bytes on macOS, 108 on Linux) is an
error, not truncated.

##### Sending files

`net.send_file(sock, file, offset, count)` sends `count` bytes of a file
(an fd from `fs.open`) starting at `offset`, or the rest of the file for
a negative `count`. On Linux and macOS it is `sendfile(2)`: the kernel
moves the bytes from the page cache to the socket, never copying them
through the program or onto the slang heap. It returns the count sent,
short only if the file ended first.

```slang
let fr = fs.open("public/app.js");
guard let file = fr else { return; }
let sr = net.send_file_until(cfd, file, 0, -1, deadline);  // the whole file
fs.close(file);
```

`net.tls_send_file` / `tls_send_file_until` do the same over TLS, which
has to encrypt in user space: the bytes go through one pooled 64 KB
buffer, still never the slang heap. A `"timeout"` leaves the stream at
an unknown offset, as with `send_until`, so close the connection. A page
that is not in the page cache is read from disk on the calling worker,
as `fs.pread` does.
##### Listener and socket options

`net.listen_with(host, port, opts)` is `net.listen` with a bind address
and options. `host` is an IP literal, IPv4 or IPv6, or `""` for any
IPv4 address. `opts` is a list of words separated by spaces or commas;
an unknown word is an error, not ignored:

| Option | Effect |
|---|---|
| `reuseport` | `SO_REUSEPORT`: several listeners on one port, the kernel spreading connections between them (one per core) |
| `v6only` | an IPv6 listener that refuses IPv4-mapped connections; without it, `"::"` takes both on every system |
| `backlog=N` | the accept queue length (default 1024; the kernel may cap it) |
| `fastopen=N` | TCP Fast Open with a queue of N, where the kernel allows it |

```slang
let lr = net.listen_with("0.0.0.0", 8080, "reuseport backlog=4096");
```

`net.set_opt(fd, name, value)` and `net.get_opt(fd, name)` set and read
options on any socket by name. Booleans are 0 or 1, and times are in
seconds:

| Name | Option |
|---|---|
| `nodelay` | `TCP_NODELAY`: send small writes now, without Nagle's delay |
| `keepalive`, `keepidle`, `keepintvl`, `keepcnt` | TCP keepalive on/off, idle time before probes, interval between them, probes before giving up |
| `quickack` | `TCP_QUICKACK` (Linux only; elsewhere the error `"option not supported on this system"`) |
| `rcvbuf`, `sndbuf` | kernel buffer sizes (Linux reads back double what was set) |
| `linger` | seconds `close` waits to flush unsent data; `-1` off (the default), `0` resets the connection |
| `broadcast` | `SO_BROADCAST`, for UDP |
| `ttl`, `multicast_ttl`, `multicast_loop` | IPv4 or IPv6 by the socket's family |
##### UDP

Datagram sockets use the same fds, reactor and deadlines as TCP. A peer
address is an opaque `bytes` value: `recv_from` hands back the sender's
and `send_to` takes it as is, so a reply never resolves a name or
formats a string. `net.udp_addr` resolves one ahead of time; print one
with `net.addr_str`.

```slang
import "net";
import "time";

guard let fd = net.udp_bind("0.0.0.0", 5353) else |e| { println(e); exit(1); }   // "" also means any IPv4 address
while true {
    let rr = net.recv_from(fd, 0);            // 0 = up to 65535 bytes
    guard let dgram = rr else { break; }
    // dgram[0] is the data, dgram[1] the sender
    net.send_to(fd, dgram[0], dgram[1]);       // echo it back
    println(net.addr_str(dgram[1]));           // "203.0.113.7:41000"
}
```

- `udp_bind(host, port)`: `host` is an IP literal (IPv4 or IPv6) or `""`.
  `udp_bind_shared` also sets `SO_REUSEADDR` and `SO_REUSEPORT`, for
  several sockets on one port: multicast listeners, or one socket per
  core.
- `udp_dial(host, port, deadline)`: a connected socket. `net.send` and
  `net.recv` work on it, and the kernel drops datagrams from anyone else.
  Use `send` on it, not `send_to`: macOS refuses an address on a connected
  socket.
- `send_to` / `send_to_until` send one whole datagram; `recv_from` /
  `recv_from_until` receive one as `[data, sender]`. A datagram longer
  than `max` is the error `"truncated"` rather than a silent cut.
- `udp_join(fd, group, iface)` / `udp_leave` manage multicast membership,
  IPv4 or IPv6 by the group's form; `iface` `""` lets the kernel choose.

An address's bytes are this process's sockaddr, not a wire format: don't
store them or send them to another machine.

See `examples/httpd/` for a minimal HTTP server on `link` plus the
`http` stdlib package.

#### TLS

`net.tls_*` adds a TLS listener/dialer on top of the plain `net`
primitives above, built on OpenSSL (linked automatically, and only
when a program actually calls one of these — a plain-TCP `net`
program stays dependency-free). A `SSL_CTX`-equivalent config is
created once (`tls_server_ctx` / `tls_client_ctx`) and reused across
many connections; each connection is a separate `rawptr` handle. A
context you no longer need is freed with `net.tls_ctx_free(ctx)`: each
connection keeps its own reference, so freeing the context while
connections made from it are still open is safe. A context made for a
single connection can be freed right after `tls_dial` / `tls_upgrade`.

```slang
import "net";

// server: load a cert + key once, reuse the context for every connection
let sctx_r: result[rawptr, str] = net.tls_server_ctx("cert.pem", "key.pem");
guard let sctx = sctx_r else { exit(1); }

let lr: result[i32, str] = net.listen(8443);
guard let lfd = lr else { exit(1); }
let ar: result[rawptr, str] = net.tls_accept(lfd, sctx);  // TCP accept + handshake
guard let sconn = ar else { exit(1); }
net.tls_send(sconn, b"hello");
net.tls_close(sconn);

// client: verify against a CA file, or "" for the system trust store
let cctx_r: result[rawptr, str] = net.tls_client_ctx("");
guard let cctx = cctx_r else { exit(1); }
let dr: result[rawptr, str] = net.tls_dial("example.com", 443, cctx);
guard let cconn = dr else { exit(1); }
let rr: result[bytes, str] = net.tls_recv(cconn, 4096);
net.tls_close(cconn);
```

Client verification is strict by default: `tls_client_ctx` enables
peer verification, and `tls_dial` checks the certificate against
*both* the CA and the hostname you asked for (`SSL_set1_host` — the
check that's easy to forget and, if skipped, leaves you with "TLS"
that validates a certificate chain without checking it belongs to
the host you're actually talking to). Sending/receiving is blocking,
same as plain `net` — call these from a `spawn`ed task if you need a
connection handled without stalling anything else.

**ALPN** (RFC 7301) negotiates the protocol during the handshake, which
is how HTTP/2 over TLS is selected — there is no in-band upgrade.
`tls_ctx_alpn(ctx, "h2,http/1.1")` sets the list on a server context (in
preference order, so the *server* decides) or the offer on a client one,
and `tls_alpn(conn)` returns what was actually negotiated, or `""` if
the peer offered nothing that overlapped. The list is comma-separated,
not the length-prefixed wire form; building that by hand is an easy way
to produce a subtly broken handshake. A client offering no protocol we
support completes the handshake without ALPN rather than failing, so it
simply falls back to HTTP/1.1.

```slang
net.tls_ctx_alpn(sctx, "h2,http/1.1");
let conn = ...;                  // after tls_accept or tls_accept_fd
if net.tls_alpn(conn) == "h2" { serve_h2(conn); } else { serve_h1(conn); }
```

`net.tls_accept_fd(cfd, sctx, deadline)` runs the server handshake on an
fd returned by `net.accept` so handshakes run concurrently in spawned
tasks rather than serializing the accept loop; on failure `cfd` stays
open for the caller to close. `net.tls_peer(ssl)` returns the peer IPv4/IPv6
address string (or `""`).

Mutual TLS: `tls_ctx_require_client(sctx, client_ca)` on the server
context demands a client certificate chained to that CA
(`SSL_VERIFY_FAIL_IF_NO_PEER_CERT`). The client presents one with
`tls_ctx_use_cert(cctx, cert, key)`. Extra server names on one
listener: `tls_ctx_add_sni(sctx, host, cert, key)` swaps in that
cert when the ClientHello SNI matches; unmatched names keep the
default `tls_server_ctx` cert. `require_client` applies to SNI
certs too, regardless of call order. TLS 1.3 can let `tls_dial`
return before the server has rejected a missing client certificate;
the first send or recv then fails. `tls_peer_certs(conn)` returns the
peer's chain, leaf first, as concatenated DER (empty when it sent none):
on a server under `require_client`, the verified client identity. Read
it with `x509.parse_der`.

**STARTTLS**: `tls_upgrade(fd, host, ctx)` runs a client handshake on a
socket from `net.dial` that has already spoken cleartext — how Postgres,
SMTP and IMAP switch to TLS. Verification is exactly `tls_dial`'s,
hostname included, which is why the host is an argument: an fd does not
remember what was dialled. On failure the fd is left open for the caller
to close; on success it belongs to the returned handle and `tls_close`
closes it. Read no further than the server's go-ahead before upgrading:
anything a man in the middle queued behind it would otherwise be trusted
as if it had arrived encrypted (libpq's CVE-2021-23222).
`tls_upgrade_until(fd, host, ctx, deadline)` bounds the handshake; a
server that stops answering part way through gives `"timeout"`.
`tls_dial_until(host, port, ctx, deadline)` is `tls_dial` with one
deadline over the lookup, the connect and the handshake: an unreachable
host gives `"timeout"` at the deadline instead of after the OS connect
timeout, which is over a minute on macOS. Like `dial`, both try every
address the name resolves to.

**TLS on a `link`**: `c.tls_accept(ctx, deadline)` runs the server
handshake on a link you already accepted, and from then on the link's
`send`/`recv` go through the session. Everything written against a link
-- `http.read_frame`, `http.write`, a whole server loop -- serves HTTPS
without a second code path, and a plain link pays one pointer test per
call. Run it in the connection's own task, not the accept loop, so one
slow handshake holds up nobody else:

```slang
fn serve(c: link, ctx: rawptr) {
    guard let _h = c.tls_accept(ctx, until_of(time.mono() + 10000000000)) else |e| {
        return;                  // a scanner, a plaintext client, a timeout
    }
    // read_frame / write on c exactly as over plain TCP
}
```

It returns `result[int, fault]`: `timeout` when the deadline passes,
`closed` when the client hangs up during the handshake (browsers'
preconnects do), and `io` with OpenSSL's reason otherwise (`tls http
request` is a plaintext client). Client certificates are checked as
`tls_accept` checks them, and `c.peer_certs()` returns the client's chain
as concatenated DER for `x509.parse_der` (empty bytes before TLS, or when
the client sent none). The session is freed, with a close_notify, when
the link is; a second `tls_accept` on the same link is an error.

**Reading and writing from two tasks**: a `link` is move-only, so one task
owns it -- and a task parked in `recv` cannot also send. `c.split()` returns
a second link on the same connection for a writer task, which is what a
server pushing to a client needs (a WebSocket broadcast, server-sent
events):

```slang
fn writer(w: link, out: chan[bytes]) {
    let mut_w = w;
    while true {
        let m = chan_recv(out);
        guard let b = m else { return; }          // closed: done
        let sr = mut_w.send_bytes(b, until_of(time.mono() + 10000000000));
        guard let _n = sr else { return; }        // the peer is gone
    }
}

let sr = c.split();
guard let w = sr else { return; }
let out: chan[bytes] = make_chan(256);
spawn writer(w, out);
// this task keeps reading c; anyone holding `out` can write to the client
```

From then on `c` only reads and the returned link only writes: a send on
the reader or a recv on the writer is an `io` fault saying which to use,
since two senders could interleave partial writes. Ending the reader (its
binding goes out of scope) shuts the connection down for both halves, so
a writer blocked on a client that stopped reading fails at once; ending
the writer leaves the reader working. Each half holds its own fd, so a
half never writes to a number the kernel has reused. Over TLS, start TLS
first (`tls_accept` on a split link is refused): both halves then share
the session, one OpenSSL call at a time. A link splits once.

#### `builder`

Assembling a result one piece at a time with `+` in a loop is
**quadratic**: `s = s + piece` allocates and copies both sides, so the cost is
the sum of every intermediate length. (One expression, `a + b + c + d`, is
joined in one go.) Building 80 KB one byte at a time takes about 160 ms
(each doubling of the length quadruples it), and a megabyte would take
about half a minute. `builder` collects the pieces
and copies each once, at the end.

```slang
import "builder";

let b = builder.new_str();
b.write("hello").write(", ").write(name).write_int(42).write_line("!");
let s = b.finish();                    // one allocation, linear in the total

let y = builder.new_bytes();
y.write_byte(104).write(b"ello").write_str(" world");
let raw: bytes = y.finish();
```

`Str` is for text and `Bytes` for binary data. Both chain, report
`size()` in bytes without assembling anything, and offer `finish()` (which
can be called again after more writes), `take()` (finish and start over)
and `reset()`. The chunk is made on the first short write, so a builder
that only takes long pieces never pays for it, and `take()` hands back a
lone piece without copying it. `Bytes.write_byte` fills a 512-byte chunk in place, so a
million single-byte writes make about two thousand allocations rather than a
million: 4 million of them take 15 ms. `Bytes` keeps a **copy** of what you
write, because bytes are mutable and a later change of yours must not
rewrite what was already written.

For assembling a `[bytes]` you already hold, `strings.join_bytes(parts,
sep)` is the counterpart of `strings.join`. `bench/builder/` prints the
naive loop beside the builder.

#### `json`

`json.decode`/`json.encode` (de)serialize `str`/`bytes` against a
concrete slang type — the target type for `decode` is inferred from
the binding's annotation, the same mechanism `ok()`/`err()` already
use to infer `result[T,E]`. There is no dynamic "JSON value" type:
every decode is checked field-by-field against the struct shape you
asked for, and a mismatch is a `result` error, not a silent `null` or
a runtime panic.

```slang
import "json";

gc struct Address { city: str, zip: str }
gc struct Person {
    name: str,
    age: i32,
    email: opt[str],      // JSON null / missing key <-> none
    tags: [str],
    addr: Address,         // structs nest
}

let p = Person{ name: "Ada", age: 36, email: some("ada@example.com"),
                tags: ["math"], addr: Address{ city: "London", zip: "SW1" } };
let s: str = json.encode(p);

let r: result[Person, str] = json.decode(s);
guard let p2 = r else { exit(1); }
```

Plain `struct`s work as well as `gc struct`s, and are cheaper to decode:
a plain struct is filled in place -- in the binding, or in a list's or
map's own slot -- so a `[Item]` of a plain `Item` is one buffer, where a
`gc struct Item` is one heap object per element. For a large array of
small records (a request body with thousands of line items) that halves
the allocations. Use `gc struct` when the record must be shared by
reference.

Supported: `gc struct` (a plain `struct` is a compile error naming it, since
the codecs read and build structs through a pointer), `opt[T]`, `[T]`,
`map[str, V]` (JSON object keys
are always strings — a map with any other key type is a compile
error), every scalar, `bytes` (RFC 4648 base64 strings on the
wire), and `timez.Time` (an RFC 3339 string: written as `rfc3339_nano()`
writes it, read with `parse_rfc3339()`'s rules, offsets applied; about
115 ns to encode and 130 ns to decode, in C, so a struct without one
compiles to exactly the codecs it did before), and `decimal.Decimal`
(written as a string of its exact text, `"19.90"`; read from a string or
a number by `decimal.parse`'s rules, from the number's text and never
through a float, also in C). `rawptr`, `chan[T]`, and
`result[T,E]` can't appear anywhere in a decode/encode target type. A
missing JSON key defaults an `opt[T]` field to `none`; for any other
field type it's a decode error. Unknown JSON keys are ignored. Struct
fields support Go-style backtick tags for wire renaming, conditional
omission, and skipping:

- `` `json:"userId"` `` renames the JSON key on both `encode` and `decode`
  (also used in decode error messages); `` `json:"-,"` `` uses a literal
  `"-"` key.
- `` `json:"userId,omitempty"` `` (or `` `json:",omitempty"` ``) omits the
  field during `json.encode` when empty (`none`, `""`, `b""`, `[]`, `{}`,
  `false`, or `0`).
- `` `json:"-"` `` skips the field during `json.encode` and initializes it
  to its zero value during `json.decode` (`none`, `""`, `b""`, `false`,
  or `0`).

Every
decode error names where it happened, composed through nesting —
`json.decode` on `{"addr":{"city":5}}` against the `Person` shape
above fails with `field 'addr': field 'city': expected a string, got
a number`. Malformed input is a decode error, never a crash. Nesting
is capped at 512 levels (deeper input is the error `maximum nesting
depth (512) exceeded`), and depth costs heap, not stack: the parser
keeps its own stack of open arrays and objects rather than recursing.
Decoding into a type that contains itself (`opt[Self]`, `[Self]`,
`map[str]Self`) does recurse once per level, so for those types alone
`json.decode` first measures the input's depth and, only when the input
is deep, grows the task's stack to fit before decoding.

Integers decode exactly, from the number as written: a 64-bit id such
as `9007199254740993` arrives intact (it is not routed through a
`double`, which is exact only up to 2^53), and every value an integer
type can hold is accepted, its limits included. A whole number written
with a fraction or exponent is still an integer (`1e3` is 1000, `5.0`
is 5); `1.5` or `1e-1` is `expected an integer`, and a value outside
the target type's range is `value … out of range for i8` (or `int`,
`u64`, …). Floats decode through a `double`, as before.

#### `proc`

Graceful shutdown and environment variables. `proc.shutdown_requested()`
turns true once the process receives `SIGTERM` or `SIGINT`; a blocked
`net.accept()`/`net.recv()`/`net.dial()` is interrupted the instant the
signal arrives (an `err` result, not a hang), so a listener loop notices
without needing `select` or a timeout.

Handling the signals is opt-in by use. A program that calls
`proc.shutdown_requested()` anywhere — in its own code or in a package it
imports — takes them over: the first `SIGTERM` or `SIGINT` only sets the
flag, and a **second** one ends the process the way the signal would
have, so a drain that never finishes cannot make it unkillable. A program
that never asks keeps the default action: the signal ends it, whether or
not it imports `proc` for anything else (`proc.getenv`, say).

`proc.active_tasks()` counts currently-running `spawn`ed tasks.
`proc.wait_idle()` parks until that count is zero, so a
shutting-down program can drain in-flight work without polling.
Called from a spawned task, neither counts the caller (nor, for
`wait_idle`, other tasks also waiting in it), so a task can drain the
rest without waiting for itself; every test under `slangc test` is such
a task.

```slang
import "net";
import "proc";
import "time";

fn accept_and_serve(lfd: i32) {
    let ar: result[i32, str] = net.accept(lfd);
    guard let cfd = ar else { return; } // interrupted, or a real error
    spawn serve(cfd);
}

let lr: result[i32, str] = net.listen(8080);
guard let lfd = lr else { exit(1); }

while !proc.shutdown_requested() {
    accept_and_serve(lfd);
}

proc.wait_idle();
```

`proc.wait_idle_until(deadline)` is `wait_idle` with a limit: true once
the program is idle, false if the deadline passed first, so a drain can
give up on a stuck connection instead of holding the shutdown forever.

##### Restarting without dropping connections

A new version of a server can take over the old one's listening sockets,
so the port never stops accepting. The old process starts the new one
with `proc.spawn_fds`, which passes the listeners as fds 3, 4, ... and
sets `LISTEN_FDS` to their count (the systemd socket-activation
convention); the new process takes them with `net.inherited()`:

```slang
import "net";
import "proc";
import "time";

// at startup: the parent's listeners if there are any, our own otherwise
let inh = net.inherited();
let lfd = -1 as i32;
if len(inh) > 0 {
    lfd = inh[0];
} else {
    lfd = net.listen(8080) ?? (-1 as i32);
}

// on a restart request: start the new binary on the same socket, stop
// accepting, and drain what is in flight for up to 30 seconds
let noenv: [str] = [];
let sr = proc.spawn_fds(["/srv/app/bin/server"], noenv, "", 0, [lfd]);
net.close(lfd);
proc.wait_idle_until(until_of(time.mono() + 30000000000));
exit(0);
```

`net.inherited()` returns `[]` when nothing was passed. It also accepts
listeners from systemd itself (checking `LISTEN_PID` when set), and it
clears the variables once read, so this program's own children do not
take the fds for theirs. Every other fd stays out of the child: sockets
and files are close-on-exec.
A process started with `proc.spawn` inherits standard input, output and
error and nothing else: every socket and file the runtime opens is
close-on-exec, so a child cannot hold a listener's port or a client's
connection open after the program closes it.

`proc.getenv(name)` reads an environment variable, returning
`opt[str]` (`none` if unset). `proc.args()` is the process argument
list (`[str]`); `args[0]` is the executable path. To parse options out of it, see
[`flags`](#flags). `proc.cwd()` is the
working directory as `result[str, str]`.

#### `fs`

POSIX file I/O on integer fds. `open` is read-only; `create` is
write/trunc. `read`/`write`/`close` use the fd; `pread(fd, off, n)` reads
at an offset. `mkdir` creates one directory. Every call returns
`result[_, str]`, except `fstat(fd)`, which is `[kind, size, mtime_sec,
mtime_nsec]` of an open file (kind 0 a regular file, 1 a directory, 2
anything else; `[]` for a closed fd). `realpath(path)` resolves `.`, `..`
and every symlink to an absolute path: what a file server compares with
its root, so a link cannot lead out of it. These calls block the
worker — use them for config and small files, not the accept loop.
To read standard input use [`io`](#io) instead: `fs.read(0, n)` works, but
waits by blocking a whole worker thread, and a program waiting on a person
at a keyboard would stall every other task with it.

```slang
import "fs";

let cr = fs.create("/tmp/note");
guard let fd = cr else { exit(1); }
fs.write(fd, b"hi");
fs.close(fd);

let or = fs.open("/tmp/note");
guard let in_fd = or else { exit(1); }
let rr = fs.read(in_fd, 16);
guard let data = rr else { exit(1); }
fs.close(in_fd);
```

#### `os`

The operating system *around* a program: the environment, the process,
and everything you can ask or do about a path without opening it. Pure
libc, so importing `os` adds no link flag.

**The `fs`/`os` boundary**: `fs` owns open file **handles** and their
contents; `os` owns paths you have not opened. `fs.mkdir` predates that
split and stays where it is rather than breaking existing programs.

| | |
|---|---|
| `os.setenv(k, v)` / `os.unsetenv(k)` | `result[bool, str]` |
| `os.environ()` | `[str]` of `KEY=VALUE` |
| `os.pid()` / `os.tmpdir()` | `int` / `str` |
| `os.hostname()` | `result[str, str]` |
| `os.exists(p)` / `os.is_dir(p)` / `os.is_file(p)` | `bool` |
| `os.size(p)` / `os.mtime(p)` | `result[int, str]` |
| `os.read_dir(p)` | `result[[str], str]` |
| `os.remove(p)` / `os.rename(a, b)` | `result[bool, str]` |

```slang
import "os";

// serve a static file, the shape this package exists for
if !os.is_file(path) {
    return not_found();
}
guard let n = os.size(path) else |e| {
    log.error("stat " + path + ": " + e);      // "No such file or directory"
    return server_error();
}
```

The three predicates are bare `bool` on purpose. "Does this exist" has
two useful answers: a missing path and an unreadable parent are both
"no, you cannot use it", and code branching on the difference is racing
anyway — the answer can change between the check and the use. The
accessors return a value that has to come from somewhere, so those
carry the errno text.

`environ()` is a list rather than a map because an environment may
legally hold a repeated key, and a map would silently drop one.
`read_dir` returns entry names without `.` and `..`, since forgetting
to filter those is how a directory walk becomes an infinite loop.
`remove` takes files and empty directories alike, so a caller need not
know which it has.

`proc.getenv`, `proc.args` and `proc.cwd` stay in `proc`; `os` adds
what `proc` has no answer for rather than duplicating it.

#### `io`

The process's standard streams: what a command-line program needs that
`print`/`println` and `proc.args()` don't already give it. Pure libc, so
importing `io` adds no link flag.

| | |
|---|---|
| `io.read_line()` | `result[opt[str], str]` — one line of stdin, without its newline |
| `io.read_all()` | `result[bytes, str]` — everything until the end of input |
| `io.eprint(s)` / `io.eprintln(s)` | `s` (a `str` or a `fault`) to stderr, nothing added |
| `io.flush()` | flush stdout |
| `io.is_tty(fd)` | `bool` — whether `fd` (0, 1, 2) is a terminal |
| `io.term_width()` / `io.term_height()` | `opt[int]` — columns / rows of the terminal; `none` without one |
| `io.read_secret()` | `result[opt[str], str]` — like `read_line`, with echo off |
| `io.raw_on()` / `io.raw_off()` | `result[bool, str]` — key-at-a-time input on / off |
| `io.read_key()` | `result[opt[str], str]` — one key press, by name |

```slang
import "io";
import "log";

print("name? ");                         // no io.flush() needed: reading flushes it
guard let maybe = io.read_line() else |e| {
    io.eprintln("cannot read input: " + e);
    exit(1);
}
guard let name = maybe else {            // none: the input ended (Ctrl-D, end of pipe)
    exit(0);
}
println("hello, " + name);
```

A loop over every line is the same two guards inside `while true`:

```slang
let total = 0;
while true {
    guard let maybe = io.read_line() else |e| { io.eprintln(e); exit(1); }
    guard let line = maybe else { break; }         // end of input
    total = total + len(line);
}
```

**`opt` inside `result`, on purpose.** The end of input is not a failure —
it is what a filter is *waiting for* — so it is `none`, the way a drained
channel is; a failed read is an `err`. That is the README's own rule
(absent data is `opt`, a bad world is `result`), at the cost of two guards.

**Lines.** `"\n"` or `"\r\n"` ends one and is not returned; an empty line is
`some("")`, which is not `none`. A final line with no terminator is still a
line. Ctrl-D on a terminal ends *one* read — the next `read_line` reads
again, as in a shell — while on a pipe or file every later call is `none`
too.

**Waiting parks the task, not the thread.** On a terminal, a pipe or a
socket, `read_line` and `read_all` wait on the same reactor as
`net.recv`, so other tasks keep running while a person thinks. (Reading
fd 0 with `fs.read` blocks a whole worker thread; with one worker that
stalls the entire program.) A regular file or `/dev/null` never blocks and
is read directly. Before it waits, `io` flushes stdout, so a prompt written
with `print` is on screen before the user types.

**Ctrl-C.** In a program that handles shutdown — one that calls
`proc.shutdown_requested()` (see [`proc`](#proc)) — the signal is not fatal:
a waiting `read_line` returns `err("interrupted")` and the program can
clean up. Otherwise Ctrl-C ends the process as usual.

**Limits.** Input is buffered in memory, so one line — or `read_all`'s
whole input — is capped at 256 MiB; past that the call returns an `err`
rather than allocating without bound. stdin is one shared stream: two
tasks reading it at once are memory-safe but see interleaved chunks, so
give it to one task.

`eprint`/`eprintln` write straight to stderr with no timestamp or level —
for the messages a command prints to a person; `log` is for a service's
diagnostics.

##### The terminal

```slang
import "io";

// a password: nothing is echoed while it is typed
print("password: ");
guard let maybe = io.read_secret() else |e| { io.eprintln(e); exit(1); }
let password = maybe ?? "";

// wrap to the window; a pipe or a file has no width
let width = io.term_width() ?? 80;
```

`read_secret` is `read_line` with the terminal's echo off for the length of
the read. The Enter is not echoed either, so it writes the newline for you.
When stdin is not a terminal (a pipe, a file, a test) it is exactly
`read_line`: nothing to turn off. `term_width` and `term_height` ask the
terminal every time, so they follow a resized window — poll them, there is
no resize event. They look at stdout, then stderr, then stdin, and are `none`
when none of the three is a terminal.

**Key by key.** `raw_on` switches stdin from line-at-a-time to key-at-a-time:
no line editing, no echo, and each key press is available as it happens.
`read_key` names it:

```slang
guard let ok = io.raw_on() else |e| { io.eprintln(e); exit(1); }   // stdin is not a terminal
while true {
    guard let maybe = io.read_key() else |e| { break; }
    guard let key = maybe else { break; }                              // end of input
    if key == "q" || key == "esc" { break; }
    if key == "up" { println("up"); }
}
io.raw_off();
```

| Key | Name |
|---|---|
| a printable character (a whole UTF-8 character) | itself: `"a"`, `"é"`, `" "` |
| Enter, Tab, Backspace | `"enter"`, `"tab"`, `"backspace"` |
| Escape | `"esc"` |
| Ctrl with a letter | `"ctrl-a"` … `"ctrl-z"` |
| Alt with a key | `"alt-x"` |
| cursor and editing keys | `"up"` `"down"` `"left"` `"right"` `"home"` `"end"` `"insert"` `"delete"` `"pageup"` `"pagedown"` |
| function keys | `"f1"` … `"f12"` |
| with modifiers | `"ctrl-right"`, `"shift-up"`, `"ctrl-shift-left"`, `"shift-tab"` — always in the order ctrl, alt, shift |

Anything else is `"unknown"`, and it is consumed whole, so a mouse report or
an unfamiliar sequence cannot leak into the next key. `read_key` waits like
`read_line` does, parking the task and not the thread, and also works on a
pipe, where it decodes the same bytes.

A lone Escape and the first byte of an escape sequence are the same byte;
what follows it within 50 ms is part of the sequence, and silence means the
Escape key. Over a slow link a sequence split across that gap reads as an
Escape followed by its tail.

**The terminal is put back.** A program that dies while the terminal is raw
leaves the person's shell with no echo and no line editing, so restoring is
not left to the caller. The terminal's original settings are saved once and
restored when the last of `raw_off` and `read_secret` ends, and also:

- when the program exits — `exit()`, a panic in the main task, falling off
  the end of `main` — so a forgotten `raw_off` costs nothing;
- when SIGINT, SIGTERM, SIGHUP, SIGQUIT or SIGABRT ends the process
  (only where the program has not installed its own handling for them).

Raw mode leaves signals on, so **Ctrl-C still works**: in a program that calls
`proc.shutdown_requested()` it makes the next `read_key` return
`err("interrupted")`; otherwise it ends the process, and the terminal is
restored first. It also leaves output
processing on, so `"\n"` still starts a new line. Not covered: `SIGKILL`
and crashes cannot be caught, and Ctrl-Z stops the process with the terminal
still raw.

`raw_on` fails with `"stdin is not a terminal"` when it is not one, so a
program can fall back to line input when it is run from a script.

#### `log`

Stderr logging with a timestamp and level. Each function accepts a
`str` or a `fault` (`to_str`/`+` already convert faults the same way),
so `err_of` bindings and `fault` values log without manual conversion.

```slang
import "log";

log.debug("cache miss for key foo");
log.info("listening on :8080");
log.warn("retrying dial after timeout");
log.error("could not load config: " + e);
log.warn(fault_timeout());
```

#### `crypto`

Hashes, MACs, key derivation, authenticated encryption and signatures
over OpenSSL: SHA-256/384/512 and their HMACs, HKDF, PBKDF2, Argon2id,
AES-256-GCM and ChaCha20-Poly1305, Ed25519, ECDSA P-256, RSA, and a
CSPRNG. Hashes and HMACs are infallible on valid inputs and return
`bytes` directly; anything that can fail returns a `result`.

```slang
import "crypto";

let h: bytes = crypto.sha256(b"abc");              // 32 bytes
let m: bytes = crypto.hmac_sha256(key, msg);       // 32 bytes
guard let b = crypto.rand(32) else |e| {
    log.error("rand failed: " + e);
}
let k = crypto.pbkdf2_sha256(password, salt, 600000, 32);   // RFC 8018
let s1: bytes = crypto.sha1(b"abc");               // 20 bytes
let d: bytes = crypto.md5(b"abc");                 // 16 bytes
```

`pbkdf2_sha256(password, salt, iterations, length)` accepts 1 to
10,000,000 iterations and a length of 1 to 1024 bytes; anything else is
an `err`. The iteration count is capped because it is often chosen by the
other side of a protocol (a SCRAM server sends it) and the whole
derivation runs without yielding the worker thread.

`sha1` and `md5` are broken for collision resistance. They exist for the
protocols that still specify them and cannot be changed -- the WebSocket
handshake (RFC 6455) hashes the client's key with a fixed GUID, Git
object ids, Postgres md5 authentication, `Content-MD5`,
legacy ETags -- and must not protect anything new.

The low-level `argon2id_raw` and `argon2id_verify` primitives support the
standalone [`argon` package](https://github.com/dolphlabs/argon), which emits
standard PHC password hashes. They accept byte passwords and salts and
validated cost parameters; verification returns `ok(false)` for a mismatch
and compares tags in constant time. Calls require OpenSSL 3.2 or newer with
Argon2id support; on older OpenSSL builds they return an error while the
other `crypto` functions remain available. Use the package's bounded PHC
parser rather than parsing stored hashes in application code.

A derivation is tens of milliseconds of work that cannot be preempted. In
a program that links the reactor (anything importing `net` or `io`, so
every server), it runs on a small pool of dedicated kdf threads while the
calling task parks, the way a DNS lookup does: a burst of logins neither
pins the pool's workers nor holds up a collection. `SLANG_KDF_THREADS`
sets the pool size (default: one per worker). Each in-flight derivation
holds its `memory_kib`, so bound how many you start, as you would any
other expensive request. Without the reactor it derives on the calling
worker.

`bcrypt_verify(password, hash) -> result[bool, str]` and
`scrypt(password, salt, n, r, p, length) -> result[bytes, str]` are for
password hashes carried over from other systems (Rails, Laravel and
Django use bcrypt; Django also scrypt), until each user logs in again
and can be re-hashed with Argon2id. Neither is for new hashes.

```slang
let ok_v = crypto.bcrypt_verify(b"hunter2", "$2y$12$...") ?? false;   // $2a$ $2b$ $2y$
let key = crypto.scrypt(b"pw", b"salt", 16384, 8, 1, 64);              // RFC 7914
```

`bcrypt_verify` reads `$2a$`, `$2b$` and `$2y$` with costs 04 to 18 (a
stored hash names its own cost, so it is capped) and only the first 72
bytes of the password, as bcrypt does; `$2x$` and the original `$2$` are
an `err`. scrypt takes N a power of two up to 2^20, r up to 32, p up to
16, at most 256 MiB (128 * N * r bytes) and 1 to 64 bytes out. Both run
on the kdf threads like Argon2id. bcrypt is eksblowfish written here
(OpenSSL has none); scrypt is OpenSSL's.

`rsa_verify_sha256(n, e, msg, sig) -> result[bool, str]` checks an
RSASSA-PKCS1-v1_5 SHA-256 signature (JWS `RS256`) against a public key
given as its raw big-endian modulus and exponent, which is what a JWKS
entry's base64url `n` and `e` decode to. `ok(false)` is a signature that
does not verify, including one of the wrong length; `err` is a key out of
bounds (a 2048- to 8192-bit modulus, a 1- to 8-byte exponent) or one
OpenSSL rejects.

```slang
import "crypto";

let r = crypto.rsa_verify_sha256(n, e, to_bytes(header_dot_payload), sig);
let valid = r ?? false;
```

**Hashes, MACs, key derivation.** `sha384`/`sha512` and
`hmac_sha384`/`hmac_sha512` (JWS HS384/HS512) sit beside the SHA-256 ones.
`hkdf_sha256(ikm, salt, info, length)` and `hkdf_sha512` are RFC 5869 HKDF:
use them to derive several keys from one secret, never a bare hash. The
length is 1 to 255 hash lengths. `constant_time_eq(a, b)` compares in
time that depends only on the length: use it for MACs, tokens and anything
else an attacker could probe a byte at a time.

```slang
let enc = crypto.hkdf_sha256(master, salt, b"cookie-encryption", 32);
let mac_ok = crypto.constant_time_eq(crypto.hmac_sha256(k, body), sent_mac);
```

**Authenticated encryption.** `seal(key, plaintext, aad)` encrypts with
AES-256-GCM under a fresh random nonce and returns nonce, ciphertext and
tag in one `bytes`. `open(key, box, aad)` checks and decrypts it. The aad
(associated data, which may be empty) is authenticated but not encrypted:
bind a cookie to its name, a record to its id. Because the caller never
chooses a nonce, it cannot reuse one, the mistake that breaks GCM
outright. A key should seal fewer than 2^32 messages this way, so rotate
it, for example via HKDF with a date in `info`. When a protocol fixes the
nonce, `aes256gcm_seal`/`aes256gcm_open` and
`chacha20poly1305_seal`/`chacha20poly1305_open` take (key, nonce, data,
aad) with a 32-byte key and a 12-byte nonce, and carry ciphertext then a
16-byte tag. Every opener returns an error, never partial plaintext, when
anything was altered.

```slang
let box = crypto.seal(key, to_bytes(session_json), b"session");
let back = crypto.open(key, box ?? b"", b"session");   // err if tampered
```

**Signatures.** Keys use the raw forms JWK and JWS use. Ed25519 has a
32-byte private seed, a 32-byte public key and a 64-byte signature.
ECDSA P-256 with SHA-256 (JWS ES256) has a 32-byte private scalar, a
65-byte uncompressed public point (`0x04 || x || y`) and a 64-byte
`r || s` signature. RSA keys are PEM text.

| | Ed25519 | ECDSA P-256 | RSA (SHA-256) |
|---|---|---|---|
| new key | `ed25519_generate()` | `ecdsa_p256_generate()` | `rsa_generate(bits)` (PEM) |
| public key | `ed25519_public_key(priv)` | `ecdsa_p256_public_key(priv)` | `rsa_public_n(pem)`, `rsa_public_e(pem)` |
| sign | `ed25519_sign(priv, msg)` | `ecdsa_p256_sign_sha256(priv, msg)` | `rsa_sign_sha256(pem, msg)` (RS256), `rsa_sign_pss_sha256` (PS256) |
| verify | `ed25519_verify(pub, msg, sig)` | `ecdsa_p256_verify_sha256(pub, msg, sig)` | `rsa_verify_sha256(n, e, msg, sig)`, `rsa_verify_pss_sha256` |
| from PEM | `ed25519_private_from_pem`, `ed25519_public_from_pem` | `ecdsa_p256_private_from_pem`, `ecdsa_p256_public_from_pem` | (sign takes PEM) |
| to PEM | `ed25519_private_to_pem(priv)` | `ecdsa_p256_private_to_pem(priv)` | (already PEM) |
| encrypt | | | `rsa_encrypt_oaep_sha256(pem, data)`, `rsa_encrypt_oaep_sha1` |
| decrypt | | | `rsa_decrypt_oaep_sha256(pem, data)`, `rsa_decrypt_oaep_sha1` |

Verifiers return `ok(false)` for a signature that does not verify
(including one of the wrong length) and `err` for a malformed key, such
as a P-256 point that is not on the curve. ECDSA signatures are
deterministic (RFC 6979) on OpenSSL 3.2 and newer, so a weak random
number generator cannot leak the key; older 3.x uses random nonces. PSS
fixes the salt at the digest length, as PS256 requires. RSA key
generation takes tens of milliseconds at 2048 bits and seconds at 4096,
without yielding, so do it at startup or in a tool. Prepared keys are
cached (up to 16), so signing or verifying repeatedly with the same keys,
as a server does with its JWT key or a JWKS, skips rebuilding them.
RSA-OAEP encrypts to a public key and decrypts with the private one, the
same hash for the label and MGF1. Use SHA-256 for anything new; SHA-1 is
there for MySQL's password exchange, and OAEP does not depend on the
hash's collision resistance the way a signature does. The `*_to_pem`
functions write a raw private key as PKCS#8 PEM, the form
`net.tls_ctx_use_cert` and `x509` take.

**X.509** lives in the `x509` package; the `crypto.x509_*` functions are
the layer under it (`x509_der`, `x509_fields`, `x509_check_host`,
`x509_verify`, `x509_csr`, `x509_self_signed`), compiled into a program
only when it calls one.

#### `sql`

A SQLite driver (linked automatically, only when a program imports
`sql`). Connections and prepared statements are opaque `rawptr`
handles, exactly like `net.tls_*`; free them with `sql.close` /
`sql.finalize`. **Every fallible call returns `result[_, str]` whose
error is SQLite's own message** — `no such table: users`, `near
"SELCT": syntax error`, `UNIQUE constraint failed: users.id` — so a
bad query stays as visible as a bad socket read (`guard let …
else |e|`), never a silent `null`. The column getters are
infallible (SQLite coerces types; an out-of-range index is a
programming error, returning `0` / `""`), so they return bare values.

| Function | Signature |
|----------|-----------|
| `sql.open(path)` | `result[rawptr, str]` — `":memory:"` for in-memory |
| `sql.close(db)` | — |
| `sql.exec(db, sql)` | `result[int, str]` — runs statement(s), returns rows changed |
| `sql.last_insert_id(db)` | `int` |
| `sql.prepare(db, sql)` | `result[rawptr, str]` |
| `sql.finalize(st)` | — |
| `sql.reset(st)` | `result[bool, str]` — clears bindings, re-run |
| `sql.bind_int/bind_float/bind_text/bind_blob(st, idx, v)` | `result[bool, str]` — `idx` is 1-based |
| `sql.bind_null(st, idx)` | `result[bool, str]` |
| `sql.step(st)` | `result[bool, str]` — `true` = row ready, `false` = done |
| `sql.col_count(st)` | `int` |
| `sql.col_name(st, i)` / `col_text(st, i)` | `str` — `i` is 0-based |
| `sql.col_int(st, i)` | `int` |
| `sql.col_float(st, i)` | `float` |
| `sql.col_blob(st, i)` | `bytes` |
| `sql.col_is_null(st, i)` | `bool` |

```slang
import "sql";
import "log";

guard let db = sql.open("app.db") else |e| {
    log.error("db open: " + e);
    exit(1);
}
sql.exec(db, "CREATE TABLE users (id INTEGER PRIMARY KEY, name TEXT)");

guard let st = sql.prepare(db, "SELECT id, name FROM users WHERE id > ?") else |e| {
    log.error("prepare: " + e);          // e.g. "no such table: users"
    exit(1);
}
sql.bind_int(st, 1, 0);
while true {
    guard let more = sql.step(st) else |e| { log.error("step: " + e); break; }
    if !more { break; }
    println(to_str(sql.col_int(st, 0)) + " " + sql.col_text(st, 1));
}
sql.finalize(st);
sql.close(db);
```

SQLite calls block the worker — use them for real work off the accept
loop (wrap in a `spawn`ed task), the same caveat as `fs`. One
connection per `rawptr`; there is no pool and no async stepping. For
Postgres, see [`pg`](#pg), which runs on the scheduler instead.

Query complexity is capped per connection so SQLite's recursion stays
inside the task stack: at most **50 terms in a compound `SELECT`**
(`UNION`/`INTERSECT`/`EXCEPT`) and an **expression depth of 400**
(roughly, terms in one `AND`/`OR` chain). SQLite's stock limits of 500
and 1000 allow a single legal query to want ~325KB of C stack, which
would force a task stack far too fat to spawn per connection. Long
`IN` lists, wide result sets, and recursive CTEs are *not* affected —
they don't recurse. Exceeding a cap is a normal error through
`result[_, str]` (`too many terms in compound SELECT`), not a crash.

#### `pg`

A **PostgreSQL** client, written in slang over `net`. A query waiting on
the server parks its task like any socket read, so unlike `sql` it does
not block a worker thread: a server can hold many database connections
on a handful of threads. Errors keep the server's own text and SQLSTATE,
through the same `result[_, str]` story as every other package.

```slang
import "pg";
import "time";
import "log";

let dl = until_of(time.mono() + 5000000000);

guard let pool = pg.new_pool("postgres://app:secret@db.internal/shop", 10) else |e| {
    log.error("db url: " + e);
    exit(1);
}

let r = pg.pool_query(pool,
    "SELECT id, name, price FROM products WHERE price < $1 ORDER BY id",
    [pg.arg_float(20.0)], dl);
guard let rows = r else |e| {
    log.error("query: " + e);   // ERROR: relation "products" does not exist (SQLSTATE 42P01)
    exit(1);
}
let i = 0;
while i < rows.count {
    println(to_str(pg.get_int(rows, i, 0)) + " " + pg.get_text(rows, i, 1));
    i = i + 1;
}
```

Every call that talks to the server takes a deadline (`until`), like
`httpc`; `until_of(0)` waits indefinitely. For `connect` it covers the
whole connection: DNS lookup, TCP connect, TLS handshake and login.

| Function | Signature |
|---|---|
| `pg.connect(url, deadline)` | `result[Conn, str]` |
| `pg.parse_url(url)` / `pg.connect_config(cfg, deadline)` | `result[Config, str]` / `result[Conn, str]` |
| `pg.query(c, sql, args, deadline)` | `result[Rows, str]` — one statement, `$1`, `$2`… parameters |
| `pg.exec(c, sql, deadline)` | `result[int, str]` — several `;`-separated statements, no parameters; rows affected by the last |
| `pg.close(c)` | — sends Terminate and closes |
| `pg.usable(c)` / `pg.in_transaction(c)` | `bool` |
| `pg.server_param(c, name)` | `opt[str]` — `server_version`, `TimeZone`, … |
| `pg.sqlstate(e)` | `str` — the SQLSTATE in an error, or `""` if it did not come from the server |

**Parameters** travel separately from the SQL text, so a value can never
be parsed as SQL, whatever it contains. Build them with `pg.arg_text(s)`,
`arg_int(n)`, `arg_float(x)` (sent exactly, not rounded), `arg_bool(b)`,
`arg_bytes(b)` (binary, for `bytea`), `arg_time(t)` (a `timez.Time`, for
`timestamptz`; Postgres keeps microseconds) and `arg_null()`. A query with
none takes `[]`.

**Results** from `query` are buffered whole in a `Rows` (for one too big
for that, see [Streaming](#streaming)): `rows.count`, `rows.columns`
(names), `rows.affected` (from the command tag, so an `INSERT` or
`UPDATE` through `query` reports its row count) and `rows.tag`. Read
cells by row and column index; `pg.col(rows, "name")` finds an index.

| Getter | Reads |
|---|---|
| `pg.get_text(rows, r, c)` | any column, in Postgres's text form (dates, `numeric`, `uuid`, `json`) |
| `pg.get_int(rows, r, c)` | `int2`, `int4`, `int8`, `oid`, and a whole-number `numeric` (what `sum()` of an integer column returns) |
| `pg.get_float(rows, r, c)` | `float4`, `float8`, `numeric`, the integer types |
| `pg.get_bool(rows, r, c)` | `bool` |
| `pg.get_bytes(rows, r, c)` | `bytea` |
| `pg.get_time(rows, r, c)` | `timestamptz` as a `timez.Time` (`result`: err for infinity or a BC date); a `timestamp` without a zone is read as UTC |
| `pg.get_decimal(rows, r, c)` | `numeric` and the integer types as an exact `decimal.Decimal`, at Postgres's scale (`result`: err for NaN, infinity or more than 38 digits) |
| `pg.is_null(rows, r, c)` | whether the cell is NULL |

The getters **panic** on NULL, on a column of a type they do not read,
on an unknown column name and on an index out of range, with a message
naming the column (`column 'email' is NULL in row 3; check pg.is_null
before pg.get_text`). Those are disagreements between the query and the
code reading it — bugs to see, not conditions to handle — and inventing a
`0` or `""` would hide them. A nullable column is checked with `is_null`
first. Like sqlx's `get`, not Go's `Scan`.

`pg.rows_as[T](rows) -> result[[T], str]` binds columns by exact field
name and decodes directly into value or `gc` structs, without rendering
rows as JSON. Annotate the result, for example:

```slang
struct User { id: int, email: str, nickname: opt[str] }
let converted: result[[User], str] = pg.rows_as(rows);
```

Extra columns are ignored. Missing optional fields and SQL NULL become
`none`; missing required fields and incompatible cells return an error
naming the row and field. Binary integers and booleans retain their types,
numeric values retain integer precision, and JSON/JSONB columns decode into
nested types. `bytea` reads into `bytes` (or a base64 `str`); timestamps
read into `timez.Time` or RFC 3339 strings, with a zone-free timestamp read
as UTC. Infinity and BC timestamps remain strings and cannot fit a `Time`.
String-keyed maps and optional row wrappers are also supported. Duplicate
names use the first column for structs and the last for maps, as JSON
decoding does. Scalar row targets are rejected; declare a row struct.

The hermetic `bench/pg_rows_as/main.sl` compares this with the previous
Zokor JSON adapter on the same 1,000-row fixture. Apple M1 Pro, ABBA x4,
twice: 1.462 ms versus 0.210 ms median per conversion; 21,038 versus 2,670
allocations and 1,494,272 versus 166,718 allocated bytes per conversion
(counted in a `--mem-verify` build).
These measure mapping alone, excluding database and request latency.

##### Pool

`pg.new_pool(url, max_open)` parses the url and connects nothing until
first use. `pool_query` and `pool_exec` take a connection, run, and give
it back, so they cannot leak one. A transaction needs several statements
on one connection, so it uses `acquire` and `release`:

```slang
guard let c = pg.acquire(pool, dl) else |e| { return; }
pg.exec(c, "BEGIN", dl);
let moved = pg.query(c, "UPDATE accounts SET balance = balance - $1 WHERE id = $2",
                     [pg.arg_int(100), pg.arg_int(from)], dl);
guard let m = moved else {
    pg.release(pool, c);    // still in the transaction: closed, never reused
    return;
}
pg.exec(c, "COMMIT", dl);
pg.release(pool, c);
```

At most `max_open` connections exist at once; a task that needs one while
all are in use waits, up to its deadline. Waiters are served in arrival
order: a release hands its connection straight to the oldest one, and
`pool_close` fails every acquire still waiting. A connection idle for
`pool.alive_check_after` (1 second) or longer is probed before reuse, and
one idle for `pool.idle_timeout` (5 minutes) is closed instead; one
released more recently is handed out as it is, so a server that ends a
session within that second fails the one statement that gets it. Set
`alive_check_after` to 0 to probe every reuse. A
connection released while broken, closed or **still inside a
transaction** is closed rather than handed on — the next caller would
otherwise run its statements inside someone else's uncommitted work.
Releasing the same connection twice panics. `pool.dials` and
`pool.reuses` count what the pool did.

##### URLs and TLS

`postgres://user:password@host:port/database?param=value`, with `%`
escapes in any part. The port defaults to 5432 and the database to the
user name. Recognised parameters are `sslmode`, `sslrootcert` (a CA
bundle to verify against, for providers that sign with their own CA),
`application_name` and `statement_cache_capacity` (below), plus `host`
and `port`, which override the ones in the authority, as in libpq. **Anything else is an error, not ignored**: a
misspelt `sslmdoe=require` that was quietly dropped would connect in
cleartext and nothing would ever say so.

| `sslmode` | |
|---|---|
| `disable` | cleartext |
| `require`, `verify-full` | TLS, with the certificate chain **and hostname verified** |
| `prefer`, `allow` | refused: they fall back to cleartext when TLS fails, which is exactly what a man in the middle arranges |
| `verify-ca` | refused: it does not check the hostname |

This differs from libpq on purpose: libpq's `require` encrypts without
checking who answered. Without `sslmode`, the default is `require` —
except for a loopback host (`localhost`, `127.x`, `::1`), where it is
`disable`, because traffic that never leaves the machine gains nothing
from TLS and local servers rarely have it set up. A server that does not
offer TLS gets a message saying to add `sslmode=disable`.

**Unix-domain sockets** are named by their directory, as libpq does:
`postgres://app@%2Fvar%2Frun%2Fpostgresql/shop` (the host
percent-encoded) or `postgres://app@/shop?host=/var/run/postgresql`. The
socket file is `<dir>/.s.PGSQL.<port>`. Postgres does not use TLS over a
socket, so `sslmode` defaults to `disable` there and `require` is an
error.

Authentication: SCRAM-SHA-256 (the default since Postgres 14), md5 and
cleartext password. SCRAM checks that the **server** knows the password
too: a server that skips its proof, or sends a wrong one, is refused.

##### Timeouts and errors

A server-side error — a syntax error, a constraint violation — leaves the
connection usable. Anything that leaves the stream at an unknown point
breaks it: an I/O error, a protocol violation, a deadline. After a
`"timeout"` the server may still be running the query, so the driver asks
it to stop with a cancel request on a separate connection, from its own
task, and returns immediately. A broken connection only returns
`connection is broken: <why>`.

```slang
let r = pg.query(c, "INSERT INTO users (email) VALUES ($1)", [pg.arg_text(email)], dl);
guard let ok_ = r else |e| {
    if pg.sqlstate(e) == "23505" {     // unique_violation
        return respond(409, "email already registered");
    }
    return respond(500, "database error");
}
```

A `Conn` is safe to share between tasks (calls take turns), but a pool is
the better tool for that.

##### Streaming

`pg.stream` runs a query like `query` but hands the rows over one at a
time, so memory holds one row however large the result, and the server
is held back by TCP flow control rather than the client reading ahead:

```slang
guard let rows = pg.stream(c, "SELECT id, body FROM events ORDER BY id", [], dl) else |e| { return; }
while true {
    guard let more = pg.next_row(c, rows, dl) else |e| { log.error(e); break; }
    if !more { break; }
    archive(pg.get_int(rows, 0, 0), pg.get_text(rows, 0, 1));   // always row 0
}
```

Each `next_row` replaces the row in `rows`, read at index 0; after the
last, `rows.affected` and `rows.tag` are set. A server error part way
through comes from `next_row`, after the rows before it. While a stream
is open the connection serves nothing else — other calls fail with
`connection is busy` — so read it to the end or call
`pg.stream_close(c, rows, dl)`. That asks the server to cancel the query,
waits until the request has been delivered (so it cannot hit a *later*
query on the same connection), then drops whatever was already sent. A
connection released to a pool mid-stream is closed.

| Function | Signature |
|---|---|
| `pg.stream(c, sql, args, deadline)` | `result[Rows, str]` |
| `pg.next_row(c, rows, deadline)` | `result[bool, str]` — `false` after the last row |
| `pg.stream_close(c, rows, deadline)` | `result[bool, str]` |

##### COPY

`COPY … FROM STDIN` bulk-loads data in COPY's text or CSV format, far
faster than one `INSERT` per row; `COPY … TO STDOUT` dumps it.

```slang
let n = pg.copy_from(c, "COPY users (id, email) FROM STDIN (FORMAT csv)",
                     to_bytes("1,a@example.com\n2,b@example.com\n"), dl);
let dump = pg.copy_to(c, "COPY users TO STDOUT (FORMAT csv)", dl);
```

| Function | Signature |
|---|---|
| `pg.copy_from(c, sql, data, deadline)` | `result[int, str]` — rows loaded |
| `pg.copy_in_start(c, sql, deadline)` | `result[bool, str]` |
| `pg.copy_in_send(c, data, deadline)` | `result[bool, str]` — any split, not only whole rows |
| `pg.copy_in_end(c, deadline)` | `result[int, str]` — rows loaded |
| `pg.copy_in_abort(c, reason, deadline)` | `result[bool, str]` — the server discards everything |
| `pg.copy_to(c, sql, deadline)` | `result[bytes, str]` — buffered, up to the 256 MiB limit |
| `pg.copy_out_start(c, sql, deadline)` | `result[bool, str]` |
| `pg.copy_out_next(c, deadline)` | `result[opt[bytes], str]` — a row's worth, `none` at the end |

The start/send/end and start/next forms stream, for data that should not
be held in memory at once. A bad row fails the whole COPY — the error
comes from `copy_in_end` (or `copy_from`) with its SQLSTATE, and nothing
was loaded. A COPY of the wrong direction is refused with `not a COPY …
FROM STDIN statement`, and a COPY through `query` or `exec` fails with a
message pointing here, the connection intact either way. Only the text
and CSV formats are meant: binary COPY data passes through untouched but
this package does not build or parse it.

##### LISTEN / NOTIFY

```slang
pg.listen(c, "jobs", dl);
while true {
    guard let got = pg.wait_notification(c, until_of(time.mono() + 30000000000)) else |e| { log.error(e); break; }
    guard let note = got else { continue; }        // 30s with nothing: none
    run_job(note.payload);
}
```

| Function | Signature |
|---|---|
| `pg.listen(c, channel, deadline)` / `pg.unlisten(c, channel, deadline)` | `result[bool, str]` — `unlisten(c, "*", dl)` for all |
| `pg.notify(c, channel, payload, deadline)` | `result[bool, str]` |
| `pg.wait_notification(c, deadline)` | `result[opt[Notification], str]` — `pid`, `channel`, `payload` |

Channel names are quoted as identifiers, so any name is safe to pass.
Notifications that arrive during other calls — even in the middle of a
query's result — are queued on the connection (up to 10,000;
`c.notes_dropped` counts any beyond that) and handed out oldest first.
**Reaching the deadline in `wait_notification` returns `none` and leaves
the connection usable**, unlike every other call: waiting is the point,
and a message cut off by the deadline is kept and completed by the next
wait. A server that ends the session while one waits (an administrator's
`pg_terminate_backend`, a restart) is an error with its SQLSTATE. Listen
on a connection of its own, not a pooled one: a pooled connection idle
long enough to be probed, with a notification waiting, fails the probe
and is closed.

##### Limits

A driver trusts the server with its memory, so what it will buffer is
capped: one protocol message at 256 MiB, and one result at 256 MiB of
cell data, which is an error rather than an allocation. A SCRAM server may
ask for at most 1,000,000 PBKDF2 iterations (Postgres uses 4096).

Measured against Postgres 16 in Docker on an Apple M1 Pro
(`bench/db/pg_big`): 1M rows of two columns in about 0.9 s and 137 MB, a
single 20 MB value in 20-100 ms.

##### Prepared statements

`query` prepares each SQL text once per connection and reuses the
statement after that, so Postgres parses and plans it once instead of
on every call: on a point read that is about 40% less database CPU
(`bench/db/pg_prepared`: 497 against 820 ms of Postgres CPU over 20,000
reads). A
first use costs no extra round trip (the Parse travels with the
query). Each connection keeps its 256 most recently used statements;
`statement_cache_capacity=N` in the url changes that, and `0` turns it
off, which a pooler that cannot carry named statements between server
connections needs (PgBouncer before 1.21 in transaction mode). On cached
runs, `int2`, `int4`, `int8`, `bool`, and `bytea` results use PostgreSQL's
binary format; the `pg.get_*` functions preserve their existing values and
text representation. Other result types stay in text format. If the server
drops a statement or a schema change alters what it returns,
the driver prepares it again and retries the query once, outside a
transaction; inside one, the error is returned, because the
transaction is already aborted. `DEALLOCATE ALL` and `DISCARD ALL` are
noticed and empty the cache. `exec` and `stream` are not prepared.

**Not supported:** binary floats, building or parsing binary COPY data,
Kerberos/GSSAPI, SCRAM channel
binding (`SCRAM-SHA-256-PLUS`), multiple hosts in one url, and SASLprep
normalisation of non-ASCII passwords (an ASCII password is unaffected).

#### `mysql`

A MySQL and MariaDB client over TCP, TLS or a Unix socket, with prepared
statements, streamed results and a pool. The API matches `pg`'s, so code
moves between the two with little change.

```slang
import "mysql";

guard let c = mysql.connect("mysql://app:secret@db.internal:3306/shop", deadline) else |e| { panic(e); }

let r = mysql.query(c, "SELECT id, name, price FROM items WHERE price < ?",
                    [mysql.arg_decimal(limit)], deadline);       // result[Rows, str]
guard let rows = r else |e| { panic(e); }
let items: result[[Item], str] = mysql.rows_as(rows);           // by column name
mysql.get_text(rows, 0, mysql.col(rows, "name"));

let ir = mysql.query(c, "INSERT INTO items (name) VALUES (?)", [mysql.arg_text("pen")], deadline);
guard let ins = ir else |e| { panic(e); }
ins.last_insert_id;                                              // the AUTO_INCREMENT value

mysql.exec(c, "BEGIN; UPDATE stock SET n = n - 1 WHERE id = 7; COMMIT", deadline);   // several statements

guard let p = mysql.new_pool(url, 16) else |e| { panic(e); }   // shared by any number of tasks
mysql.pool_query(p, "SELECT 1", [], deadline);
```

**query and exec.** `query` runs one statement with `?` parameters, as a
server-side prepared statement cached per connection (256 by default,
`statement_cache=N`), so parameter values never pass through the SQL
text. It returns the rows, or for an INSERT or UPDATE an empty result
whose `affected` and `last_insert_id` say what it did. `exec` sends text
and runs any number of statements: migrations, schema, `BEGIN … COMMIT`.

**Results** read like `pg`'s: `col`, `is_null`, `get_text`, `get_int`,
`get_float`, `get_bool` (tinyint(1)), `get_bytes` (BLOB and BINARY,
NULs intact), `get_time` (DATETIME, TIMESTAMP and DATE, read as UTC),
`get_decimal` (exact), and `rows_as[T]`, which binds by column name
through the same compiled decoder as `pg.rows_as`. Values past 2^63 in a
BIGINT UNSIGNED arrive exactly as text. `stream` with `next_row` reads a
large result one row at a time. A result held whole is bounded at
256 MiB.

**Connecting.** `sslmode=require` (the default except for loopback
hosts and Unix sockets) means TLS with the certificate and host name
verified; `sslrootcert=` names a CA bundle. `prefer` is refused, because
falling back to cleartext is what an attacker in the middle arranges.
Supported authentication:

- `mysql_native_password` (MariaDB's default)
- `caching_sha2_password` (MySQL 8's default)
- `sha256_password`
- `mysql_clear_password` (over TLS only)
- switching between them when the server asks

When `caching_sha2_password` needs the password itself, it goes over
TLS or a Unix socket. Without either, it is encrypted with RSA-OAEP to
`server_public_key=/path/key.pem`. Fetching the key from the server is
only done with `allow_public_key_retrieval=true`, since on an
unencrypted connection anyone in the middle can send their own key.
`time_zone=+00:00` sets the session time zone after connecting.

**Failures.** Errors read `mysql: ERROR 1062 (23000): Duplicate entry
…`; `mysql.error_code(e)` and `mysql.sqlstate(e)` take them apart. A
server error leaves the connection usable. A timeout or I/O error breaks
it, and after a timeout the statement is killed from a second connection
(`KILL QUERY`), so it does not run on. The server is never sent a local
file (`LOAD DATA LOCAL` is not offered).

**Cost.** Cells live in the connection's receive buffers, a handful of
objects per result, and binary-protocol numbers and dates are written
into one more. Against a MySQL 8.4 container, 100,000 rows of three
columns buffer in about 37 ms (`bench/db/mysql_rows`, Apple M1 Pro). A
point query takes about 0.13 ms, nearly all of it Docker's network round
trip: a bare `mysql.ping` takes 0.105 ms.

#### `redis`

A **Redis** client, written in slang over `net` like `pg`: commands
waiting on the server park the task on the reactor instead of
blocking a worker thread. Errors keep the server's own text through
the same `result[_, str]` story as every other package.

The protocol core is usable now; pooling, cluster
routing and pub/sub are all here too. `connect` dials with a
deadline, runs `AUTH` and `SELECT`, and hands back a `Conn` that any
task may share -- one round trip at a time, serialized by an
internal lock. `do` runs one command; a reply that violates the
protocol breaks the connection for good, while a server-side command
error only fails that call. Heavier use goes through `Pool`
(shared connections with idle probing), `Cluster` (slot routing
with MOVED/ASK handling and same-slot checks), explicit `MULTI`
transactions on direct Conns, and pull-model pub/sub where the
caller drives `sub_next` (a 4-line pump feeds a `chan` when push
suits better).

```slang
import "redis";
import "time";
import "log";

let dl = until_of(time.mono() + 5000000000);
guard let c = redis.connect("redis://:secret@cache.internal:6380/2", dl) else |e| {
    log.error("connect: " + e);
    exit(1);
}

// encode a command to wire bytes (binary-safe values pass through)
let wire: bytes = redis.encode([to_bytes("SET"), to_bytes("k"),
                                to_bytes("v")]);

// run it; at most one command is ever in flight per Conn
let r = redis.do(c, [to_bytes("PING")], dl);

// decode one reply; ok(none) means feed more bytes and retry,
// err means the bytes violate the protocol
let dr: result[opt[redis.Decoded], str] = redis.decode(wire);

// cluster hash slot of a key (0..16383), honouring {...} hash tags
let s: int = redis.slot("{user1000}.following");

// connection strings parse into Configs for pooling and clusters
let ur = redis.parse_url("redis://alice:secret@cache.internal:6380/2");

// pooled and clustered use underneath (see the table)
let pr = redis.new_pool("redis://cache.internal:6380", 8);

redis.close(c);
```

| Function | Signature |
|---|---|
| `redis.encode(args)` | `bytes` — one command as a RESP2 array of bulk strings |
| `redis.decode(buf)` / `redis.decode_at(buf, pos)` | `result[opt[Decoded], str]` — one reply plus bytes consumed |
| `redis.slot(key)` | `int` — cluster hash slot with `{...}` tag support |
| `redis.parse_url(url)` | `result[Config, str]` — `redis://` / `rediss://` |
| `redis.connect(url, deadline)` / `redis.connect_config(cfg, deadline)` | `result[Conn, str]` — dial, `AUTH`, `SELECT` |
| `redis.do(c, args, deadline)` | `result[Reply, str]` — one command round trip |
| `redis.close(c)` / `redis.usable(c)` | — shutdown / may commands still be attempted |
| strings | `ping`, `echo`, `get`, `set`, `set_ex`, `set_nx`, `del_keys`, `exists`, `expire`, `pexpire`, `ttl`, `pttl`, `persist`, `incr`, `decr`, `incr_by`, `decr_by`, `append`, `strlen`, `mget`, `mset` |
| hashes | `hset`, `hget`, `hgetall`, `hdel`, `hexists`, `hkeys`, `hvals`, `hlen`, `hincr_by` |
| lists | `lpush`, `rpush`, `lpop`, `rpop`, `llen`, `lrange`, `ltrim`, `lindex`, `lrem` |
| sets | `sadd`, `smembers`, `srem`, `scard`, `sismember`, `spop` |
| sorted sets | `zadd`, `zrange`, `zrange_scores`, `zrank`, `zscore`, `zrem`, `zcard`, `zincr_by` |
| keys | `key_type`, `rename`, `rename_nx`, `scan` (`KEYS` omitted on purpose) |
| pool | `new_pool`, `new_pool_config`, `acquire`, `release`, `pool_do`, `pool_close` |
| cluster | `new_cluster`, `cluster_do`, `cluster_refresh`, `cluster_close`, `c*` typed wrappers, same-slot multi-key checks |
| transactions | `multi`, `queue`, `exec`, `discard`, `watch`, `unwatch` (direct Conns; pool and cluster routing stay out) |
| scripting | `eval`, `evalsha` with NOSCRIPT fallback |
| pub/sub | `subscribe`, `sub_add`, `sub_next`, `sub_remove`, `sub_close` (pull model; pump pattern in docs) |
| streams | `xadd`, `xadd_maxlen`, `xrange`, `xrevrange`, `xlen`, `xtrim`, `xdel`, `xread`, cluster `cxadd`/`cxlen`/`cxread` (groups deferred) |

A reply is a `redis.Reply`: `kind` is one of `REPLY_SIMPLE`,
`REPLY_ERROR`, `REPLY_INT`, `REPLY_BULK` or `REPLY_ARRAY`, with the
payload in `text`, `num`, `bulk` (`none` for nil) or `items` (empty
with `is_nil` for a nil array).

Replies default to a 256 MiB wire-byte limit and 1,000,000 aggregate array
elements, including nested arrays. `Config.max_reply_bytes` and
`Config.max_reply_values` can be raised for larger legitimate reads; each must
remain positive, and the existing per-bulk, per-array, line, and nesting
limits still apply. An over-limit reply fails and makes its connection
unusable.

**Not supported yet:** consumer groups, RESP3, replica reads.

#### `nats`

A client for [NATS](https://nats.io): publish, subscribe (plain and queue
groups), headers, request/reply, flush and drain, keepalive, and automatic
reconnection with resubscription. It covers core NATS, not JetStream.

```slang
import "nats";

guard let nc = nats.connect("nats://127.0.0.1:4222", deadline) else |e| { panic(e); }

guard let sub = nats.subscribe(nc, "orders.*") else |e| { panic(e); }   // or queue_subscribe(nc, subj, "workers")
nats.publish(nc, "orders.new", b"{\"id\":1}");
let m = nats.next_msg(sub, deadline);                     // result[opt[Msg], str]: none at the deadline

let h: map[str][str] = {};
h["Trace-Id"] = ["abc"];
nats.publish_headers(nc, "audit", h, body);

let reply = nats.request(nc, "pricing.quote", b"BTC", deadline);   // result[Msg, str]
nats.respond(nc, request_msg, b"42");
nats.drain(nc, deadline);                                 // unsubscribe, let in-flight arrive, close
```

URLs are `nats://host:port` or `tls://host:port`, optionally with
`user:pass@` or `token@`. `options(url)` gives an `Options` to adjust before
`connect_with`:
- **Servers and identity:** `servers` (tried in turn), `name`.
- **Authentication:** `user`/`pass`, `token`, `nkey_seed`, or a user JWT and
  seed via `with_creds(o, creds_file_text)`. NKeys sign the server's nonce
  with Ed25519.
- **TLS:** `tls`, `ca_path`, and `tls_first` for servers with
  `handshake_first`. By default `INFO` arrives in clear and the client
  upgrades before sending `CONNECT`, so credentials travel only over TLS.
- **Delivery and keepalive:** `pending` (see below), `ping_interval`,
  `max_pings_out`.
- **Reconnection:** `reconnect`, `max_reconnects`, `reconnect_wait`,
  `reconnect_buffer`.

**One connection, one reader.** A reader task parses what the server sends
and hands each message to its subscription's channel, so `next_msg` parks
rather than polls. A subscriber that falls more than `pending` (default
1,024) messages behind loses the newest ones and counts them in
`sub.dropped`, rather than stalling every other subscription. This is the
NATS "slow consumer" rule.

**Deadlines.** Each connection has one timer task that is parked while
nothing waits on a deadline; deadlines resolve to within 10 ms.

**Writes coalesce.** Publishes append to one buffer, and a flusher task
writes it out after a short wait (20 µs, or 200 µs while a publisher is
streaming). A publisher that fills 32 KB first writes it itself.

**Reconnection.** When the connection breaks, or the server stops answering
pings, the reader redials the servers in turn with jittered backoff, sends
`CONNECT` and every live `SUB` again, then replays what was published in
the meantime, up to `reconnect_buffer` (8 MiB). Delivery is at most once,
as in core NATS: a message written into a connection just as it broke is
lost. `reconnects(nc)`, `is_connected(nc)` and `last_error(nc)` report the
state.

`request` uses one shared inbox subscription for every request on the
connection. If no subscriber is listening, the server's "no responders"
status makes it fail at once rather than at its deadline. A `-ERR
'Permissions Violation'` leaves the connection up; any other `-ERR` or a
malformed frame drops and redials it. Subjects are validated (no
whitespace, no empty tokens, no wildcards in a publish), and header names
and values are refused if they would inject protocol lines.

#### `s3`

S3-compatible object storage, signed with AWS Signature Version 4: AWS S3,
Cloudflare R2, MinIO and the rest.

```slang
import "s3";
import "proc";

let r = s3.new_client("https://s3.eu-west-1.amazonaws.com", "eu-west-1", access_key, secret_key);
// or s3.from_env(proc.getenv): AWS_ACCESS_KEY_ID, AWS_SECRET_ACCESS_KEY,
// AWS_SESSION_TOKEN, AWS_REGION, S3_ENDPOINT
guard let c = r else |e| { panic(e); }

s3.put_object(c, "uploads", "avatars/42.png", png, "image/png", deadline);   // ok(etag)
s3.get_object(c, "uploads", "avatars/42.png", deadline);                     // ok(bytes)
s3.get_range(c, "uploads", "logs/today", 0, 1023, deadline);                 // first KiB
s3.head_object(c, "uploads", "avatars/42.png", deadline);                    // ok(some(Object)) or ok(none)
s3.delete_object(c, "uploads", "avatars/42.png", deadline);
s3.list_objects(c, "uploads", "avatars/", "/", "", 1000, deadline);          // ok(Page); page.next continues
s3.put_large(c, "backups", "db.dump", dump, "", 16 * 1048576, deadline);     // multipart
s3.presign_get(c, "uploads", "avatars/42.png", 900);                         // ok(url) for 15 minutes
s3.presign_put(c, "uploads", "incoming/x.bin", 300);
```

The payload is hashed into the signature (`x-amz-content-sha256`), so a
body altered in transit is refused by the server. Signing keys are cached
for the day they belong to. Errors carry S3's own code and message
(`s3: NoSuchKey: The specified key does not exist.`).

**Addressing and listing.** Addressing is path-style by default
(`endpoint/bucket/key`), which MinIO, R2 and most compatible stores want.
Set `c.path_style = false` for virtual-host style (`bucket.endpoint/key`).
`list_objects` returns up to 1000 keys a page in key order. Pass `page.next`
to get the next page; with a delimiter, deeper keys fold into
`page.prefixes`.

**Multipart.** `create_multipart`, `upload_part`, `complete_multipart` and
`abort_multipart` are the raw steps (every part but the last at least
5 MiB). `put_large` drives them, uploading in one request when the data
fits in a part, and aborting if a part fails so no orphaned parts are left
to be billed.

**Presigned URLs** last 1 second to 7 days. `presign_at` signs at a given
time, for tests and for URLs several servers must agree on.

**Google Cloud Storage** speaks the same protocol through its XML API with
HMAC keys (Cloud Storage settings, Interoperability): use
`s3.new_client("https://storage.googleapis.com", "auto", access_id, secret)`.
HMAC keys belong to a service account. For service-account JSON keys or
the metadata server, use the separate `dolphlabs/gcs` package.

#### `sigv4`

AWS Signature Version 4 for any service. `s3` signs with it, and so do
clients for SQS, SNS and the rest.

```slang
import "sigv4";

let s = sigv4.new_signer(access_key, secret_key, "eu-west-1", "sqs");
s.session_token = token;                    // temporary credentials, or leave ""
let h: map[str]str = {};
h["content-type"] = "application/x-amz-json-1.0";
h["x-amz-target"] = "AmazonSQS.SendMessage";
let amzdate = sigv4.amz_date_now();         // "20150830T123600Z"
let auth = sigv4.sign(s, "POST", "sqs.eu-west-1.amazonaws.com", "/", {}, h,
                      sigv4.payload_hash(body), amzdate);
// send Authorization: auth, X-Amz-Date: amzdate, the headers in h, and
// X-Amz-Security-Token when there is a token
let url_query = sigv4.presign(s, "GET", host, "/", {}, 900, amzdate);
```

`sign` signs the given headers plus `host`, `x-amz-date` and any security
token. The signing key is derived once a day per signer and replaced as a
whole, so a request never pairs one day's date with another day's key.
`derive_key`, `authorization` and `presign_query` are the same steps for a
caller that keeps its own key, as `s3` does. `uri_encode` and
`canonical_query` encode the way SigV4 signs. The tests use AWS's published
test-suite vectors.

**Limits.** Objects are read and written whole, in memory (or as one byte
range). Redirects are not followed, since a redirect would change the host
the signature covers.

#### `regex`

Regular expressions on `str` or `bytes`, matched by slang's own
Thompson NFA — no external library, so a program that matches text
stays as dependency-free as a plain TCP one. `compile` returns an
opaque `rawptr` handle (freed with `regex.free`, like `net.tls_*` and
`sql`), and a bad pattern comes back as a descriptive
`result[rawptr, str]`.

**Matching is linear time, always.** There is no backtracking, so the
classic catastrophic pattern `(a+)+$` — which makes a backtracking
engine take exponential time on a hostile input — runs in the same
microseconds here as any other pattern. That is the point of choosing
this engine for a server language: patterns and subjects both arrive
from the network. The price is the RE2/Go one, and it is not
negotiable: **no backreferences and no lookaround**. Both require
backtracking; `(?=...)` and friends are a compile error, not a silent
mis-parse.

| Function | Signature |
|----------|-----------|
| `regex.compile(pat)` | `result[rawptr, str]` |
| `regex.free(re)` | — |
| `regex.groups(re)` | `int` — number of capture groups |
| `regex.is_match(re, s)` | `bool` — `s` is a `str` |
| `regex.is_match_bytes(re, b)` | `bool` — `b` is `bytes` |
| `regex.find(re, s)` / `find_bytes(re, b)` | `[int]` |
| `regex.find_at(re, s, from)` / `find_bytes_at(re, b, from)` | `[int]` |

`find` returns byte offsets as `[start, end, g1start, g1end, ...]`, or
an **empty list** when there is no match — so the result is GC-owned
and there is no match handle to leak. `find_at` starts at an offset,
which is how you walk every match.

```slang
import "regex";

guard let re = regex.compile("(\\d{4})-(\\d{2})-(\\d{2})") else |e| {
    log.error("bad pattern: " + e);   // e.g. "missing ) at offset 9"
    exit(1);
}

if regex.is_match(re, "due 2026-09-09") {
    let m = regex.find(re, "due 2026-09-09");
    println(to_str(m[0]) + ".." + to_str(m[1]));   // whole match: 4..14
    println(to_str(m[2]) + ".." + to_str(m[3]));   // year:        4..8
}
regex.free(re);
```

Supported: literals, `.`, classes `[a-z]` `[^...]` `[[:digit:]]`,
escapes `\d \D \w \W \s \S \b \B \A \z \xHH`, quantifiers
`* + ? {n} {n,} {n,m}` and their lazy `?` forms, groups `(...)` and
`(?:...)`, alternation `|`, anchors `^ $`. Matching is leftmost-first
(Perl-style priority), and `.` does not match `\n`.

Subjects are matched with an explicit length, so a `bytes` containing
NUL matches correctly rather than stopping at the NUL — and `\D`
matches a NUL byte like any other non-digit.

Bounds, so a hostile pattern can't exhaust memory or stack: 4096
compiled instructions, 100 nesting levels, 32 capture groups, and
`{n,m}` counts up to 1000. Each is a descriptive compile error, never
a crash.

A compiled regex is safe to share across tasks, and is meant to be:
it carries a small pool of reusable match buffers, so concurrent
matchers allocate nothing per match. Compiling is the expensive part
(it is also the only part that grows the task stack) — compile once,
match many times, ideally not once per request.

**Where this lands on speed.** Measured single-threaded on
`^(GET|POST|PUT) (/[a-z0-9/_-]*) HTTP/1\.([01])$` against a 26-byte
subject, 200k iterations, on an Apple M1 Pro (`bench/pkg/regex`):

| engine | matches/sec | on `(a+)+$` vs a hostile input |
|--------|-------------|-------------------------------|
| slang `regex` (`find`) | ~1.33M | 4µs, correct answer |
| slang `regex` (`is_match`) | ~2.4M | |
| POSIX `regexec` (macOS libc) | ~0.94M | fast here, but no limits |
| PCRE2 (interpreted) | ~9.4M | 0.12s, then gives up (`MATCHLIMIT`) |
| PCRE2 (JIT) | ~36M | 0.02s, then gives up — JIT does not save it |

So: ~1.4x faster than libc's POSIX engine, and several times slower
than PCRE2 on *benign* input — PCRE2's interpreter and especially its
JIT are very good, and this is an honest gap. The trade is deliberate:
on adversarial input the ordering inverts completely, because linear
time is a guarantee here and a hope there. `is_match` is markedly
cheaper than `find` (it binds no capture slots at all), so prefer it
when you only need a yes/no. Matching scales with tasks — ~6M/sec
across 16 on 8 cores.

Because matching never grows the task stack, regex is cheap to use per
connection: 600 concurrently-live tasks each matching and then parking
peak at **11 MB RSS** on Linux (4 KB pages; 17 MB on an M1's 16 KB pages)
— about 5x lighter than the same shape holding `sql` connections (56 MB),
which does grow every task's stack.

#### `http2`

HTTP/2 framing and HPACK header compression (RFC 9113, RFC 7541),
written in slang — the frame codec is what the bitwise operators were
added for.

```slang
import "http2";

guard let fr = http2.decode(buf, 0, 16384) else |e| { return; }   // one frame, bounds-checked

let d = http2.decoder_new(4096);            // per-connection HPACK state
guard let hs = http2.decode_block(d, fr.payload, 64) else |e| { return; }
for i in 0..len(hs) {
    println(hs[i].name + ": " + hs[i].value);
}
```

Frame layer: `decode` / `encode` / `header_bytes`, the reserved bit
masked off the stream id as the RFC requires, `strip_padding`, and the
common control frames (`settings_frame`, `settings_ack`, `ping_ack`,
`rst_stream`, `goaway`, `window_update`).

HPACK: prefix integers, string literals, the 61-entry static table, a
dynamic table with the RFC's +32-per-entry accounting and eviction, and
a **canonical Huffman decoder**. Header blocks decode through
`decode_block`; `encode_block` builds one.

The encoder is deliberately **stateless** — every field goes out as a
static-table index or a literal *without* indexing, and nothing is added
to a dynamic table on the encode side. That is conformant and it removes
a whole bug class: an encoder's dynamic table must stay in lockstep with
the peer's decoder table, and any drift silently corrupts every later
block on the connection.

Bounds against hostile peers: a frame longer than the advertised
`SETTINGS_MAX_FRAME_SIZE` is refused before allocating, `decode_block`
takes a `max_headers` cap (a small compressed block can otherwise expand
without limit), a Dynamic Table Size Update above the agreed maximum is
rejected, and NUL in a field name or value is the protocol error RFC
9113 §8.2.1 says it is. Huffman padding must be under 8 bits and all
ones, and EOS inside a string is refused.

Validated against **nghttp2** — the HPACK implementation curl and the
browser stacks use — in both directions: blocks it produces decode here,
and blocks produced here inflate there. Those fixtures are baked into
`tests/http2` as literals, so the suite needs no nghttp2 to run.

**Connection layer, with concurrent streams.** One task reads frames and
dispatches each request to its own `spawn`ed handler; every byte leaving
the connection goes through a single writer task fed by a `chan[bytes]`.
No mutex is involved, and none is needed: each channel message is a
complete frame sequence written with one `net.send`, so handlers cannot
interleave inside a frame, and a HEADERS block plus its CONTINUATIONs
stays contiguous by construction (RFC 9113 §6.2) rather than by careful
ordering. Frames for different streams interleave at frame boundaries,
which is what multiplexing means.

Measured: four 500ms requests multiplexed on one connection complete in
**0.51s**; served one at a time they take 2.03s (`bench/h2mux`).

The connection is addressed by a **`Transport`**, not a `link`. `link`
is move-only, so `spawn writer_task(c)` consumes it and the reader can
no longer use it — the two-task design is impossible with that type. A
`Transport` is freely copyable, and one reader plus one writer in
opposite directions on a socket is safe. `net.recv` also returns
`bytes` directly, so no byte-at-a-time copy sits on the read path.

A `Transport` is either a plain fd or a TLS handle, and everything above
it is identical either way:

```slang
http2.transport_fd(fd)     // h2c: cleartext, prior knowledge
http2.transport_tls(ssl)   // h2 over TLS, from net.tls_accept
```

```slang
fn handle(stream: i32, path: str, wch: chan[http2.WMsg]) {
    let hs: [http2.Header] = [];
    // The body goes over UNFRAMED: the writer owns the peer's windows,
    // so it decides how it is cut into DATA frames and when each may go.
    chan_send(wch, http2.response_msg(stream as int, "200", hs,
                                      to_bytes("hello")));
}

fn serve(fd: i32) {
    let cn = http2.conn_new();
    let rd = http2.reader_new();
    let wch: chan[http2.WMsg] = make_chan(32);
    let lim = http2.default_limits();
    spawn http2.writer_task(fd, wch, lim.write);

    guard let _p = http2.accept_preface(rd, fd, wch,
            until_of(time.mono() + lim.handshake)) else { return; }
    while true {
        guard let req = http2.read_request(cn, rd, fd, wch, lim) else |e| {
            if http2.is_timeout(e) { /* slow peer; shed it */ }
            chan_close(wch);
            return;
        }
        spawn handle(req.stream as i32, req.path, wch);
    }
}
```

Verified against real `curl --http2-prior-knowledge`: GET, POST with a
body, five requests multiplexed on one connection, and a 64KB upload
that exercises DATA chunking and flow-control `WINDOW_UPDATE`.

##### Deadlines

Every read and every write is bounded, so a peer that connects and then
dribbles — or one that stops reading our responses — is disconnected
rather than left holding a task forever. `http2.Limits` carries four
separate budgets because they defend against four different peers:

| Budget | Covers |
|---|---|
| `handshake` | connect → valid client preface |
| `idle` | no request in flight, waiting for the next frame |
| `request` | first HEADERS octet → END_STREAM |
| `write` | one `writer_task` send |

`idle` is deliberately generous (2 minutes by default): an HTTP/2
connection sitting open with no streams is completely normal, and timing
it out aggressively breaks correct clients. `request` is the strict one
and applies to the request **as a whole** — it is never refreshed by
incoming frames, so dribbling DATA one octet at a time cannot extend it.
That distinction is the whole defence; a per-read timeout would never
fire against a slowloris, because every individual read makes progress.

`http2.is_timeout(e)` distinguishes a slow peer from a broken one, so a
server can answer the first with `GOAWAY` / `E_ENHANCE_YOUR_CALM`.
`tests/http2_deadline` runs all three attacker shapes — silent,
idle-after-handshake, and octet-at-a-time dribbling — against a server
with sub-second budgets and requires all three to be shed.

##### Flow control

DATA is flow-controlled at two levels, per-stream and per-connection
(RFC 9113 §5.2), and the server may not exceed either. Both windows live
in the writer task, because they are connection-wide state that the
**read** side replenishes (`WINDOW_UPDATE` arrives there) and the
**write** side spends — routing both into one task is what makes the
accounting correct without a lock.

A handler therefore hands over its body unframed and moves on. If the
peer's window is too small, the *body* waits in the writer's queue, not
the handler's task — a peer advertising a tiny window costs a queue
entry rather than a parked task.

`SETTINGS_INITIAL_WINDOW_SIZE` adjusts every open stream's window by the
delta rather than resetting it, and does not touch the connection window
(§6.9.2). A `WINDOW_UPDATE` that would push a window past 2³¹−1 is a
`FLOW_CONTROL_ERROR` and ends the connection with a `GOAWAY` rather than
being clamped.

`tests/http2_flow` drives both levels: a client advertising a 100-octet
stream window against a 5000-octet body, and a client with a large
stream window against a 100000-octet body where the default 65535
connection window is what binds. Each phase checks the exact octet the
server stops at, that it resumes for exactly the credit granted, and
that the resumed bytes carry the right content for their absolute offset
in the body.

##### TLS and ALPN

Browsers speak HTTP/2 **only** over TLS, and only when ALPN negotiates
it — there is no in-band upgrade in a browser. So h2c alone, however
conformant, cannot serve one.

The server advertises what it can speak, and then checks what was
actually chosen:

```slang
net.tls_ctx_alpn(sctx, "h2,http/1.1");     // offer both, h2 preferred
// ... net.tls_accept(lfd, sctx) -> ssl
if !http2.alpn_is_h2(net.tls_alpn(ssl)) {
    // the peer picked http/1.1; serve it as HTTP/1.1 or hang up
}
let t = http2.transport_tls(ssl);
```

Checking is not optional politeness. A server that offers `http/1.1`
must expect to get it, and feeding an HTTP/1.1 client into the frame
parser produces `bad connection preface` — true, but a poor explanation
of what went wrong.

`tests/http2_tls` runs both halves over a real handshake: h2 frames
across `SSL_read`/`SSL_write`, and an http/1.1-only client being
declined rather than misparsed.

##### Unified HTTP/1.1 + HTTP/2 TLS server

`http2.serve_tls` (and `http2.serve_tls_fn` for stateless handlers, plus
`http2.serve_tls_conn` for pre-accepted SSL sessions) advertises `"h2,http/1.1"`
via ALPN and automatically dispatches each accepted TLS connection into
either the concurrent HTTP/2 loop or an HTTP/1.1 keep-alive loop over the
same `http.Request` + `http2.ResponseWriter` interface:

```slang
import "http";
import "http2";
import "net";

fn handle(ctx: MyState, req: http.Request, w: http2.ResponseWriter) {
    if req.path == "/stream" {
        w.set_header("content-type", "text/plain; charset=utf-8");
        let _h = w.write_header(200);
        let _1 = w.write(to_bytes("part 1\n"));
        let _2 = w.write(to_bytes("part 2\n"));
        let _f = w.finish();
        return;
    }
    let _r = w.respond(http.ok_text("proto=" + w.proto()));
}

let sctx_r = net.tls_server_ctx("cert.pem", "key.pem");
guard let sctx = sctx_r else { exit(1); }
let lr = net.listen(8443);
guard let lfd = lr else { exit(1); }
let _s = http2.serve_tls(lfd, sctx, http2.default_server_config(), state, handle);
```

`ResponseWriter` provides `proto()`, `peer_addr()`, `set_header()`,
`add_header()`, `write_header()`, `write()`, `finish()`, `abort()`, and
`respond()`. Streaming `write()` emits chunked transfer encoding on
HTTP/1.1 and flow-controlled `DATA` frames with per-chunk completion
backpressure (`stream_data_sync_msg`) on HTTP/2. `ServerConfig` configures
`limits`, `read_timeout_ns`, `write_timeout_ns`, `idle_timeout_ns`,
`max_body_bytes`, and `max_conns`. `tests/http2_unified_tls` verifies
both protocols on one listener, keep-alive reuse, concurrent H2
multiplexing, chunked/streaming bodies, `HEAD`, `204`, and `>64 KB`
flow-control backpressure.

##### Interop

Checked against **Go's `golang.org/x/net/http2`**, which shares no
ancestry with nghttp2 (curl's stack, and where the HPACK fixtures came
from) — agreement between two implementations that share code proves
less than it appears to. It covers a GET, a 50KB POST, a 200KB response
verified byte-for-byte against its absolute offset, and six concurrent
streams on one connection. Run it with `sh tests/http2_interop/run.sh`;
it skips cleanly without a Go toolchain.

##### Stream floods

The connection layer cannot cap concurrency by itself: it does not spawn
the handlers, *you* do. (slang has function values now, so handing it a
callback would compile — but a callback would only move the same
question inside, and the gate below is the answer either way.) So the
bound is a **gate** — a token channel you hold.
`gate_enter` takes a token and blocks when none are left, `gate_leave`
returns one, and that blocking is the backpressure: the reader stops
pulling frames while every slot is busy.

Without it, a peer that sends 1000 requests down one connection gets
1000 concurrent handler tasks — measured, against a
`SETTINGS_MAX_CONCURRENT_STREAMS` of 100 that we were advertising and
not keeping. Advertising a limit you do not enforce is worse than
advertising none, because peers size their behaviour by it.

`gate_drain` also makes shutdown safe. Closing the writer channel while
handlers are still in flight panics them with *send on closed channel*,
and draining is what knows when none are left.

**The one rule: `gate_leave` must run on every path out of a handler**,
error returns included. A lost token permanently shrinks that
connection's capacity; losing all of them wedges that one connection —
bounded and visible, not a crash, but not something to leave in.

Separately, `RST_STREAM` is counted. A peer that opens a stream and
cancels it immediately (CVE-2023-44487, *Rapid Reset*) never looks
concurrent, so a cap alone never trips; after a burst of 100 free
cancellations, a peer whose resets outnumber half of what it opened
ends the connection. Cancelling is legitimate — a browser navigating
away resets its in-flight streams — so the burst and the ratio are both
needed to tell a normal client from a flood.

`tests/http2_flood` drives both shapes, resetting and not, and fails if
either exceeds the cap.

##### Client

The same pieces, from the other end: a `Transport`, one `writer_task`,
one reader. `client_start` performs the handshake and returns a `Client`
whose own reader task routes each response to the task that asked for
it, so `client_call` is safe from any number of tasks on one connection:

```slang
guard let c = http2.client_start(http2.transport_tls(ssl), http2.default_limits()) else |e| { return; }
let none_h: [http2.Header] = [];
let r = http2.client_call(c, "GET", "https", "api.example", "/v1/users", none_h,
                          b"", 2000000000, 1048576);   // timeout ns, max body
guard let resp = r else |e| { return; }
println(resp.status + " " + to_str(len(resp.body)));
http2.client_close(c);
```

`client_call` allocates stream ids (odd, increasing, in wire order),
waits for a slot under the peer's `SETTINGS_MAX_CONCURRENT_STREAMS`
(capped by `Limits.max_concurrent`), and times each call out on its own:
an expired call is reset with `RST_STREAM(CANCEL)` and answers
`"timeout"`, and the late response's header block is still decoded so
HPACK state stays in step for the rest of the connection. A `Response`
carries `status`, `headers`, `body` and `trailers`. Calls are never
retried; a stream refused by `GOAWAY` says so, since only those are safe
to repeat elsewhere.

For one stream at a time without the reader task: `client_preface`, then
`client_request_msg` sent to the writer and `client_read_response` for
that stream. Requests are validated rather than cleaned up: header names
must be lowercase tokens, values may not contain CR or LF, and
connection-specific fields (`connection`, `host`, `transfer-encoding`,
`upgrade`, `te` other than `trailers`) are refused. Responses that RFC
9113 calls malformed are refused too: no `:status`, a pseudo-header in
trailers, a `content-length` the body does not match, `PUSH_PROMISE`
(the client disables push).

On the server side, `response_trailers_msg` builds a response that ends
in trailers (gRPC's status travels in them): the body goes out as DATA
without `END_STREAM`, then the trailers as a final HEADERS frame.

The client's peer SETTINGS handling also fixed one server bug:
`SETTINGS_HEADER_TABLE_SIZE` bounds the *peer's* decoder (RFC 7541
§4.2), and resizing our own decoder table to it made a peer that
advertised a small table unable to use the dynamic table it was entitled
to. And a writer that can no longer write now keeps taking messages until
its channel closes, so a producer is never left blocked behind it.

##### Known gaps

`PRIORITY` is validated but not acted on: it is deprecated in RFC 9113
§5.3.2, so ignoring the prioritisation is conformant, but a malformed
frame is still rejected as the connection error it is (§6.3) rather than
waved through to desync the stream. No browser has been run against the
TLS path yet — the machinery is there and tested against slang's own
client, but a real browser is different evidence.

#### `http3`

HTTP/3 (RFC 9114) and QPACK (RFC 9204) client and server over QUIC
(`net.quic_*`, OpenSSL 3.5+), written in slang.

```slang
import "http3";
import "net";

guard let ctx = net.quic_client_ctx("") else |e| { return; }
guard let client = http3.dial("example.com", 443, ctx, 5000000000) else |e| { return; }
guard let resp = http3.get(client, "example.com", "/", 5000000000) else |e| { return; }
println(resp.status);
http3.close(client);
```

- **QUIC varints & framing** (`varint_encode`, `varint_decode`, `encode_frame`,
  `read_frame`, `encode_settings`, `encode_goaway`, `is_reserved_frame`,
  `alt_svc_header`): RFC 9000 §16 62-bit variable-length integers and RFC 9114
  frames with GREASE/unknown-frame skipping.
- **QPACK** (`qpack_encode`, `qpack_decode`): all 99 RFC 9204 static table
  entries, literal field lines, and canonical Huffman decoding (reusing
  `http2.huff_decode`), advertising `SETTINGS_QPACK_MAX_TABLE_CAPACITY = 0` so
  header blocks never block on encoder/decoder streams.
- **Client & Server** (`dial`, `request`, `get`, `close`; `listen`, `serve_fn`,
  `serve_one_conn`, `close_server`): concurrent multiplexed bidirectional QUIC
  streams per connection, response trailers, and `H3_REQUEST_CANCELLED` stream
  resets on deadline expiry. On OpenSSL < 3.5, `net.quic_*` returns a clear
  runtime error while varint/QPACK/frame helpers remain usable everywhere.

#### `strings`

Search, trim, case, split and join on `str`. The package cannot be named
`str` because that token is the type — the same reason Go calls its own
`strings`.

```slang
import "strings";

strings.find("hello world", "world");   // 6, or -1
strings.rfind("a/b/c", "/");            // 3
strings.contains("hello", "ell");
strings.has_prefix("hello", "he");
strings.has_suffix("hello", "lo");
strings.count("a,b,c", ",");            // 2
strings.hash("user:42");                // a 64-bit hash, never negative: in-process only

strings.trim("  hi \r\n");              // "hi" (space/tab/CR/LF)
strings.trim_start(s); strings.trim_end(s);
strings.to_upper("hi"); strings.to_lower("HI");   // ASCII only

strings.slice("hello", 1, 3);           // "el"
strings.slice("hello", -3, 5);          // "llo" — negative counts back
strings.repeat("ab", 3);                // "ababab"
strings.replace("a,b,c", ",", " | ");

strings.split("a,b,,c", ",");           // ["a", "b", "", "c"]
strings.join(parts, ",");               // the inverse of split
strings.join_bytes(parts, b",");        // the same for [bytes]: sized once, copied once

strings.from_float(0.1 + 0.2);          // "0.30000000000000004"

strings.escape_html("<a href='x'>");    // "&lt;a href=&#39;x&#39;&gt;"
strings.escape_js("it's </script>");    // "it\u0027s \u003c/script\u003e"
```

`escape_html` writes `& < > " '` as character references, which is safe
in text and in a quoted attribute of either quote. `escape_js` makes the
inside of a JavaScript string literal of any quote (`'`, `"` or a
backquote), safe inside `<script>` and inside an attribute. Both return
the input itself, with no allocation, when nothing needs escaping.
`template` escapes every value through them.

`from_float` returns the shortest text that `to_float` reads back as
exactly the same number, as `to_str`, `println`, `inspect` and
`json.encode` now do too (they used six significant digits, so
`to_str(123456789.125)` was `"1.23457e+08"`). The difference is the
names: `from_float` writes NaN and the infinities as `NaN`, `Infinity`
and `-Infinity`, where `to_str` writes `nan`, `inf` and `-inf`.

This is a compiler-provided native package, and it has to be: `str`
supports `len`, `+` and `==` and nothing else — it cannot be indexed or
sliced — so none of it could be written in slang without converting to
`bytes` and back on every call. `byteutil` covers the `bytes` side.

Three behaviours worth knowing:

- **Indices are byte offsets and the case operations are ASCII-only.**
  `str` is UTF-8 bytes, and these are byte operations, which is what
  protocol text (header names, methods, config keys) wants. For text
  people type, use `unicode`: characters, case folding and
  normalisation.
- **`slice` clamps rather than panics.** Slicing is how you narrow a
  string you just searched, and a `find` that returned -1 on the line
  above should not turn the next line into a crash. A negative index
  counts from the end.
- **`split` and `join` are exact inverses.** Adjacent separators produce
  empty elements, so the result always has `count(s, sep) + 1` elements
  and `join(split(s, sep), sep) == s` for any non-empty separator. An
  empty separator splits into single bytes.

#### `unicode`

Text as people write it: UTF-8 validation, characters rather than bytes,
case-insensitive comparison and canonical normalisation, from the Unicode
18.0 tables. Use it for usernames, display names, length limits and search;
`strings` stays the tool for protocol text.

```slang
import "unicode";

unicode.valid(s);                       // strict UTF-8: no overlongs or surrogates
unicode.valid_bytes(body);              // the same check on bytes, before to_str
unicode.count("café 😀");               // 6 characters (len is 10 bytes)
unicode.truncate(bio, 160);             // first 160 characters, none split
unicode.runes("aé");                    // [97, 233]: code points
unicode.encode(0x1F600) ?? "";          // "😀"; none for a surrogate or U+0000

unicode.fold("Straße");                 // "strasse": full case folding
unicode.equal_fold("STRASSE", "straße"); // true
unicode.nfc(name);                      // composed form: store and compare this
unicode.nfd(name);                      // decomposed form
unicode.is_nfc(name);                   // true when nfc(name) == name
```

The same text can arrive as different bytes: `é` is one code point
(U+00E9) from most keyboards and two (`e` + U+0301) from some, so two
strings that both display as `café` can compare unequal. Normalise with `nfc` at the boundary,
before storing or comparing. For a case-insensitive key, such as a
username that must be unique however it is capitalised, store
`unicode.nfc(unicode.fold(unicode.nfd(name)))`, or compare with
`equal_fold`, which implements the Standard's canonical caseless match
(D145) and so treats `"STRASSE"`, `"straße"` and a decomposed spelling as
equal.

**Invalid UTF-8 is repaired, not guessed at.** The checks report it
(`valid` is false, `is_nfc` is false); every transform (`fold`, `nfc`,
`nfd`, `truncate`, `runes`) replaces each malformed sequence with U+FFFD,
as the Standard recommends, so its output is always valid UTF-8. Code that
must reject bad input rather than repair it calls `valid` first.

**Cost.** Native, reading each `str` in place. `valid`, `valid_bytes`,
`count`, `is_nfc` and `equal_fold` allocate nothing on the GC heap, and
`fold`, `nfc`, `nfd` and `truncate` return their input itself, with no
allocation, when it is already in the requested form, which covers ASCII
and nearly all real text. Long runs of combining marks are reordered in
linear time, so hostile input cannot make normalisation quadratic. The
tables add about 125 KB to a program that imports the package, and
nothing to one that does not.

Out of scope: compatibility normalisation (NFKC/NFKD, which maps `ﬁ` to
`fi` and full-width letters to ASCII), grapheme clusters (a flag emoji
or an accented letter can be more than one code point, and `truncate`
counts code points), and locale-specific casing (Turkish dotted and
dotless i).

The tables come from the Unicode data files under the Unicode License v3.
Its notice is compiled into every program that imports `unicode`, so the
binary carries it wherever it goes; see `THIRD_PARTY.md` and
`LICENSES/Unicode-3.0.txt`.

#### `encoding`

Hex, base64, base64url, base32, percent-encoding and query strings — the ways
arbitrary bytes travel through a channel that only carries text. The
package also converts binary64 floats to and from little-endian bytes for
binary protocols such as BSON.

```slang
import "encoding";

encoding.hex_encode(crypto.sha256(b"abc"));   // "ba7816bf8f01cfea..."
encoding.base64_encode(b"aladdin:opensesame");// HTTP Basic credentials
encoding.base64url_encode(sig);               // a JWT segment: -_ alphabet, no padding
encoding.url_encode("a b&c");                 // "a%20b%26c"
encoding.form_encode("a b&c");                // "a+b%26c"
encoding.float64_to_le(1.5);                   // exact IEEE-754 bytes, low byte first
encoding.json_tape("{\"a\":[1,2]}");        // ok([5,5,1,0,11, 7,2,0,2,3, 4,5,2,5,10, ...]): see below
encoding.xor_mask(head, payload, key);         // head ++ (payload XOR key, repeated): a WebSocket frame
encoding.base32_encode(secret);               // "JBSWY3DPEHPK3PXP" -- a TOTP secret
encoding.base32_decode("jbswy3dpehpk3pxp");   // either case, padded or not
encoding.crockford_encode(id_bytes);          // "7ZQ4M1X0" -- a code people read aloud
encoding.crockford_decode("7zq-4ml-xo");      // hyphens skipped, l read as 1, o as 0

let q = "/search?q=hello+world&page=2";
guard let term = encoding.query_get(q, "q") else { return; }   // "hello world"
encoding.query_keys(q);                                        // ["q", "page"]
```

| Function | Signature |
|---|---|
| `encoding.hex_encode` | `(b: bytes) -> str` |
| `encoding.hex_decode` | `(s: str) -> result[bytes, str]` |
| `encoding.base64_encode` | `(b: bytes) -> str` |
| `encoding.base64_decode` | `(s: str) -> result[bytes, str]` |
| `encoding.base64url_encode` | `(b: bytes) -> str` |
| `encoding.base64url_decode` | `(s: str) -> result[bytes, str]` |
| `encoding.url_encode` | `(s: str) -> str` |
| `encoding.url_decode` | `(s: str) -> result[str, str]` |
| `encoding.form_encode` | `(s: str) -> str` |
| `encoding.form_decode` | `(s: str) -> result[str, str]` |
| `encoding.query_get` | `(url: str, key: str) -> opt[str]` |
| `encoding.query_keys` | `(url: str) -> [str]` |
| `encoding.float64_to_le` | `(value: float) -> bytes` |
| `encoding.float64_from_le` | `(bytes: bytes) -> result[float, str]` |
| `encoding.json_tape` | `(text: str) -> result[[int], str]` |
| `encoding.xor_mask` | `(head: bytes, data: bytes, key: bytes) -> bytes` |
| `encoding.base32_encode` | `(b: bytes) -> str` |
| `encoding.base32_decode` | `(s: str) -> result[bytes, str]` |
| `encoding.base32hex_encode` | `(b: bytes) -> str` |
| `encoding.base32hex_decode` | `(s: str) -> result[bytes, str]` |
| `encoding.crockford_encode` | `(b: bytes) -> str` |
| `encoding.crockford_decode` | `(s: str) -> result[bytes, str]` |
| `encoding.csv_record` | `(data: bytes, from: int, sep: int, quote: int, flags: int) -> [int]` |

Like `regex`, `strings` and `os` — and unlike `crypto` and `sql` — this
is pure computation, so importing it adds no link flag.

Five things worth knowing:

- **Encoders are infallible; decoders are not.** Any byte string has a
  hex form, so `hex_encode` returns a bare `str`. Decoding takes input
  the program did not produce — a query string, a header, a token — so
  every decoder returns `result[_, str]`, and the message names the byte
  offset it gave up at. "invalid base64" about a 400-character token is
  not a diagnosis.

- **`url_*` and `form_*` differ only in `+`, and that is exactly why
  they have separate names.** In `application/x-www-form-urlencoded` a
  space is `+`; in a URI it is `%20`. Decoding a form body with
  `url_decode` leaves literal `+` where every space belongs, and nothing
  reports it — the failure surfaces later as a lookup that does not
  match. One function with a flag would make that the default mistake.

- **`%00` is an error, not a truncation.** `url_decode` and
  `form_decode` return `str`, which is NUL-terminated, so a decoded zero
  byte would silently cut the value short. They refuse it and say so.
  `hex_decode` and `base64_decode` return `bytes`, which carries an
  explicit length, so a zero byte there is ordinary data and round-trips
  exactly.

- **Float bytes are exact and little-endian.** `float64_to_le` and
  `float64_from_le` preserve the IEEE-754 binary64 bit pattern, including
  signed zero and NaN payload bits. `float64_from_le` accepts exactly
  eight bytes and returns an error for any other length.

- **`query_get` is `opt`, and `query_keys` is a list.** A missing
  parameter is absent data, not bad data, so it is `opt[str]` — the
  README rule above. Keys come back as a list rather than a map because
  a query may legally repeat a key and a map would have to drop one,
  the same reason `os.environ` is a list. `query_get` takes the first
  value; a bare `?debug` is present with an empty value, not absent.

- **`json_tape` is where things are, not a copy of them.** It validates
  a JSON document (RFC 8259, nesting up to 512) in one C pass and returns
  five ints per value, in document order: kind (0 null, 1 bool, 2 number,
  3 string, 4 list, 5 object, 7 key; plus 8 for a string or key holding
  an escape), the entry after the value's subtree, its child count, and
  its byte span (a string's inside, between the quotes). A reader walks
  it, skips a subtree in one step, and materialises only the strings it
  reads (`strings.from_bytes` over the span). `template` reads its data
  this way; use `json.decode` when the shape is known.
- **base32 decodes leniently and strictly at once.** `base32_decode`
  takes either case, with or without `=` padding, because TOTP secrets
  arrive in every combination. It refuses a tail of 1, 3 or 6
  characters, which holds no whole byte, and a tail whose leftover bits
  are not zero. That input is a mistyped or truncated secret, and
  decoding it anyway would yield a different key that fails later and
  less clearly. Python's decoder accepts `MZ======`; this one does not.
  `base32hex` (RFC 4648 §7) sorts in the same order as the bytes it
  encodes. Crockford's alphabet leaves out I, L, O and U so a code read
  aloud cannot be misheard; its decoder reads I and L as 1 and O as 0,
  and skips hyphens. Strip spaces from a secret shown in groups before
  decoding it.

Percent-escapes are emitted uppercase (RFC 3986 §2.1) and hex digests
lowercase (what `sha256sum`, git and every API that returns one use).
Both decoders accept either case.

##### Range requests

`http.parse_range(header, size)` reads a `Range` header for a resource of
`size` bytes. It gives `ok([])` to send the whole resource (no header, or
one worth ignoring: malformed, a unit other than bytes, more than 16
ranges), `ok(ranges)` to answer 206 with those ranges (clipped to the
end, suffix ranges like `bytes=-500` resolved), or an error to answer 416
with `Content-Range: bytes */size`. `http.content_range(r, size)` gives
the `Content-Range` value. With `net.send_file`, a range of a file goes
straight from the page cache.

#### `httpc`

An HTTP/1.1 and HTTP/2 **client** — the mirror of `http`, which serves.
Speaks `http://` and `https://` with automatic TLS ALPN HTTP/2 negotiation
and connection pooling, streaming request/response bodies, redirects, and
`HTTP_PROXY` / `HTTPS_PROXY` / `NO_PROXY` (+ HTTPS `CONNECT`) proxy support.

```slang
import "httpc";
import "time";

let dl = until_of(time.mono() + 5000000000);   // 5s for the whole request

guard let resp = httpc.get("https://api.example.com/users?id=1", dl) else |e| {
    log.error("request failed: " + e);
    return;
}
println(to_str(resp.status) + " " + to_str(len(resp.body)) + " bytes");

// a POST, and a header the request owns
let req = httpc.new_request("POST", "https://api.example.com/users");
req.headers["Authorization"] = "Bearer " + token;
req.body = to_bytes(payload);
let r2 = httpc.send(req, dl);
```

| Function | Signature |
|---|---|
| `httpc.get` | `(url: str, deadline: until) -> result[Response, str]` |
| `httpc.head` | `(url: str, deadline: until) -> result[Response, str]` |
| `httpc.post` | `(url: str, content_type: str, body: bytes, deadline: until) -> result[Response, str]` |
| `httpc.send` | `(req: Request, deadline: until) -> result[Response, str]` |
| `httpc.open` | `(req: Request, deadline: until) -> result[StreamResponse, str]` |
| `httpc.new_request` | `(method: str, url: str) -> Request` |
| `httpc.set_body_stream` | `(req: Request, ch: chan[bytes], content_length: int)` |
| `httpc.header` | `(r: Response, name: str) -> opt[str]` |
| `httpc.parse_url` | `(url: str) -> result[Url, str]` |
| `httpc.new_client` | `() -> Client` |
| `httpc.client_get` / `client_head` | `(c: Client, url: str, deadline: until) -> result[Response, str]` |
| `httpc.client_post` | `(c: Client, url: str, content_type: str, body: bytes, deadline: until) -> result[Response, str]` |
| `httpc.client_send` | `(c: Client, req: Request, deadline: until) -> result[Response, str]` |
| `httpc.client_open` | `(c: Client, req: Request, deadline: until) -> result[StreamResponse, str]` |
| `httpc.stream_read` | `(sr: StreamResponse, deadline: until) -> result[opt[bytes], str]` |
| `httpc.stream_read_all` | `(sr: StreamResponse, max_bytes: int, deadline: until) -> result[bytes, str]` |
| `httpc.stream_close` | `(sr: StreamResponse)` |
| `httpc.stream_header` | `(sr: StreamResponse, name: str) -> opt[str]` |
| `httpc.idle_count` / `h2_count` | `(c: Client) -> int` |
| `httpc.enable_http2` / `disable_http2` | `(c: Client)` |
| `httpc.set_proxy` / `set_no_proxy` | `(c: Client, proxy_url: str)` / `(c: Client, no_proxy_list: str)` |
| `httpc.disable_proxy` | `(c: Client)` |
| `httpc.close_idle` | `(c: Client)` |
| `httpc.enable_cookies` / `clear_cookies` | `(c: Client)` |
| `httpc.set_cookie` | `(c: Client, url: str, set_cookie_line: str)` |
| `httpc.cookies` | `(c: Client, url: str) -> [Cookie]` |
| `httpc.parse_cookie_date` | `(s: str) -> int` (unix ns, or -1) |
| `httpc.new_reverse_proxy` | `(upstream_url: str) -> result[ReverseProxy, str]` |
| `httpc.new_reverse_proxy_with_client` | `(upstream_url: str, c: Client) -> result[ReverseProxy, str]` |
| `httpc.proxy_serve` | `(p: ReverseProxy, req: http.Request, w: http2.ResponseWriter)` |

`Request` carries `method`, `url`, `headers`, `body`, `body_stream` (optional
`chan[bytes]` set with `set_body_stream`), `content_length`, `max_redirects`
(default 5, `0` disables following) and `ca_path` (`""` = the system
trust store). `Response` carries `status`, `status_text`, `proto`
(`"HTTP/1.1"` or `"HTTP/2"`), `headers`, `body` and `url` — the last being
the URL that actually answered, which after a redirect is not the one you
asked for. `StreamResponse` carries `status`, `status_text`, `proto`,
`headers`, `url` and `set_cookies`, with `read`, `read_all`, `close` and
`header` methods so large bodies and SSE streams never buffer in memory.

The deadline covers the whole request, connecting included: a host that
never answers the SYN fails at the deadline, over plain TCP and TLS
alike.

Separate from `http` rather than folded into it because `http` imports
only `byteutil`, while a client necessarily imports `net` — and for a
TLS request that drags `-lssl`/`-lcrypto` onto the link line of every
program that merely wanted to serve HTTP.

Five things worth knowing:

- **A 404 is a `Response`, not an `err`.** The `result` is about whether
  the exchange happened — DNS, connect, TLS, framing. A server that
  answers "no" answered. Collapsing the two would make a 404 and a
  connection refusal indistinguishable at the call site, and they need
  different handling.

- **Certificates are verified, and there is no flag to stop that.**
  Verified against `expired`, `self-signed` and `wrong.host` on
  badssl.com: all three are refused, a valid one is accepted. For an
  internal service signed by a private CA, set `ca_path` to that
  bundle — the answer is a different trust anchor, never a disabled
  check.

- **Credentials do not survive a cross-origin redirect.** `Authorization`,
  `Cookie` and `Proxy-Authorization` are dropped when the scheme, host
  or port changes, because the server that sent the `Location` chose
  where it points, and that is exactly how a token gets exfiltrated.
  Same-origin redirects keep them.

- **Redirect method rules follow browsers, not the RFC's original
  wording.** 303 always becomes GET; 301 and 302 after a POST also
  become GET and drop the body, which is what every browser and curl do
  and therefore what servers expect. 307 and 308 exist to preserve the
  method, so they do. A redirect loop stops at `max_redirects` and hands
  back the last 3xx rather than spinning.

- **Everything a server can make you allocate has a ceiling** — 64 KiB
  of headers, 32 MiB of body, and a bounded chunk-size line. A client
  talks to servers it does not control, so a buffer sized on their
  say-so is a denial of service arriving through an ordinary call.

##### Connection pooling

`httpc.get` and friends are one-shot: a connection per request, closed
afterwards, with `Connection: close` sent so the server does not hold
it open. A **`Client`** keeps idle connections and reuses them — up to
`max_idle_per_host` per origin (default 4), for `idle_timeout`
nanoseconds (default 30s), and 64 across all origins.

```slang
let c = httpc.new_client();          // share one across tasks
let r = httpc.client_get(c, "https://api.example.com/v1/items", dl);
```

The one-shot functions ARE a client — one that keeps nothing — so
framing, redirects, decompression and every security rule are one code
path, and cannot drift between the two.

A `Client` is safe to share between tasks: the pool is behind a
`mutex`. Its `dials` and `reuses` fields and `httpc.idle_count(c)` make
its behaviour checkable rather than asserted.

- **Every pooled connection is probed before use.** Servers close idle
  connections on their own timers (Node's default is 5 seconds), and a
  request written onto one fails indistinguishably from the server
  failing mid-request. The probe is `net.idle_alive` — one non-blocking
  `MSG_PEEK`, no latency, nothing consumed.
- **A dropped request is retried once, and only if it is idempotent.**
  If a reused connection dies before a single response byte arrives,
  GET/HEAD/PUT/DELETE/OPTIONS/TRACE retry on a fresh connection. POST
  does not: it may already have been acted on, and sending it twice
  could charge a card twice. The probe is what protects a POST; the
  retry is the backstop for the race between probe and write.
- **The pool key includes `ca_path`.** A connection verified against
  one trust anchor is never handed to a request that asked for another —
  tested over real TLS: the second request, demanding a different CA,
  fails verification instead of riding the verified connection.
- **Reuse requires a clean end:** HTTP/1.1, no `Connection: close`, a
  framed body read exactly, and nothing left over. A body delimited by
  the connection closing is never reused.

Client operations come in two equivalent forms: handle-first package
functions — `httpc.client_get(c, url, dl)`, the same idiom as
`sql.exec(db, ...)` — and methods, `c.get(url, dl)`. The methods are
`get`, `head`, `post`, `send`, `idle_count`, `close_idle`,
`enable_cookies`, `clear_cookies`, `set_cookie` and `cookies` on `Client`,
and `header` on `Response`. `c.get` and the one-shot `httpc.get` share a
name; the method is the pooled client's, the function is not.

##### Decompression

Requests carry `Accept-Encoding: gzip, deflate` and responses are
decoded transparently — **unless the caller set `Accept-Encoding`
themselves**, in which case the body comes back exactly as sent. A
caller who asked for gzip wants the gzip (to proxy it, to store it), and
decompressing behind their back would hand them something else.

- The decoded size is held to the same 32 MiB ceiling as a plain body.
  Without that the wire limit would mean nothing: 32 MiB of gzip holds
  tens of gigabytes.
- `deflate` is tried as zlib (what RFC 9110 says it means) and then as
  raw DEFLATE (what a real share of servers send under that name).
- After decoding, `Content-Encoding` and `Content-Length` are removed:
  both describe the bytes that crossed the wire, not the body in hand.
- An encoding the client did not ask for and cannot read is left alone,
  header included — visible, not silent.

##### Cookies

RFC 6265, with RFC 6265bis's rules for `Secure` and the `__Secure-` /
`__Host-` prefixes. **Off by default** — the opposite of a browser, on
purpose:

```slang
let c = httpc.new_client();
httpc.enable_cookies(c);             // this Client now acts as ONE identity
```

A browser's jar belongs to one person. A server's `Client` is usually
shared, one per process, used on behalf of every user it serves, and a
jar there would store user A's session cookie and send it on user B's
request. Go's `http.Client` makes the same call. Turn the jar on for a
`Client` that represents one identity: a scraper, a test driver, an
integration with a login-based API.

- **Cookies are applied per redirect hop.** A cookie set by a `302` reaches
  the page it points to, which is how nearly every login works; a
  redirect to another host carries that host's cookies, not the first
  one's.
- **Refused:** a `Secure` cookie from `http://` (a network attacker could
  otherwise overwrite an https session); a `Domain` the host does not
  belong to; a bare single-label `Domain` such as `com`; a `Domain` that
  is part of an IP address; `__Host-` without `Secure`, or with a
  `Domain`, or with a path other than `/`; a line with no `=`; anything
  over 4096 bytes. `Secure` cookies are only ever sent over https.
- **Scoping:** a cookie set without `Domain` goes back to *exactly* that
  host (`127.0.0.1` and `localhost` are different scopes); `Path=/p`
  matches `/p` and `/p/x` but not `/pathx`. Longer paths are sent first.
- **Expiry:** `Max-Age` wins over `Expires` whatever order they arrive
  in, and a past date or `Max-Age=0` deletes. Dates are parsed with RFC
  6265's lenient algorithm, since servers send RFC 1123, RFC 850 with
  two-digit years and asctime alike; `httpc.parse_cookie_date` exposes it.
- **Limits:** 50 cookies per domain and 3000 in total, evicting the oldest,
  so a server flooding the jar pushes out its own cookies first.
- **`Response.set_cookies`** holds each `Set-Cookie` line separately. Use
  it rather than `headers["set-cookie"]`: repeated headers are joined
  with `", "`, and an `Expires` date contains a comma, so two joined
  lines cannot be split apart again.

##### Streaming reverse proxy

`httpc.new_reverse_proxy(upstream_url)` (and `new_reverse_proxy_with_client`)
returns a `ReverseProxy` whose `proxy_serve` function (and `.serve` method)
plugs directly into `http2.serve_tls`:

```slang
let pr = httpc.new_reverse_proxy("http://127.0.0.1:9000");
guard let proxy = pr else { exit(1); }
let _s = http2.serve_tls(lfd, sctx, http2.default_server_config(),
                         proxy, httpc.proxy_serve);
```

- **Upstream pooling:** reuses both HTTP/1.1 keep-alive connections and
  ALPN-negotiated HTTP/2 multiplexed sessions via its internal
  `httpc.Client`. Set `proxy.ca_path` for HTTPS upstreams with private CAs.
- **Hop-by-hop & forwarded headers:** strips RFC 9110 §7.6.1
  hop-by-hop fields and any field named in `Connection` on both request
  and response, preserves repeated `Set-Cookie` headers, sets
  `X-Forwarded-For`, `X-Forwarded-Host`, and `X-Forwarded-Proto`, and
  returns `502` / `504` on upstream errors or timeouts.
- **Zero-buffering streaming + backpressure:** copies `StreamResponse`
  chunks incrementally into `ResponseWriter.write`, propagating
  downstream TLS/HTTP/2 flow-control backpressure and aborting cleanly on
  mid-stream client resets (`tests/httpc_reverse_proxy`).

**No public-suffix list is applied**, and the consequence is stated
rather than left to be discovered: a response from `a.example.co.uk` may
set a cookie for `Domain=co.uk`, and this jar will then send it to every
`*.co.uk` host. Nothing in slang ships a suffix list, and an embedded
copy goes stale. The bare-TLD rule stops `Domain=com`; it does not stop
that case.

**Not done, deliberately:** no multipart bodies, no public-suffix list.

#### `runtime`

What the program's runtime is doing, for a `/debug` endpoint or metrics.

```slang
import "runtime";

let s = runtime.stats();
println(to_str(s.rss_bytes / 1048576) + " MB resident, " + to_str(s.tasks) +
        " tasks, longest GC pause " + to_str(s.gc_pause_max_ns / 1000) + " us");
```

`runtime.stats()` returns `gc_majors` and `gc_minors` (collections so
far), `gc_pause_total_ns` and `gc_pause_max_ns` (time the program was
stopped for them), `heap_live_bytes` (live after the last full
collection), `heap_new_bytes` (allocated since), `rss_bytes` and
`rss_peak_bytes` (resident memory now and at most), `tasks` (spawned
tasks running, the caller included if it is one) and `workers` (OS
threads running tasks). The counters are kept whether or not anything
reads them, at a few atomic adds per collection; reading them is a few
loads and one system call.

For live task inspection and built-in profiling (`pprof`-style text
endpoints and `SIGQUIT` task dumps):

- `runtime.task_dump()` snapshots all running, runnable, and parked tasks
  with task IDs, wait reasons (`chan recv`, `chan send`, `mutex`,
  `select`, `join`, `sleep`, `net io`, `wait_idle`,
  `blocking call`), and spawn `file.sl:line`.
- `runtime.cpu_profile(duration_ms)` samples active workers at 100 Hz and
  aggregates hotspots resolved to Slang function names and source lines.
- `runtime.heap_profile()` formats GC/RSS totals and allocation hotspots
  (sampled every 512 KB by default; tune or disable via
  `SLANG_ALLOC_PROFILE_RATE`).
- `runtime.pprof_text(path)` dispatches `/debug/pprof/`, `/debug/pprof/tasks`,
  `/debug/pprof/heap`, `/debug/pprof/cpu?ms=500`, and `/debug/pprof/stats`
  directly for HTTP debug routes.
- Sending `SIGQUIT` (`kill -QUIT <pid>`) writes the live task dump to
  stderr without terminating the process.
#### `oidc`

OAuth 2.0 and OpenID Connect for a client: sign users in with Google,
Microsoft, Okta, Auth0, Keycloak and the like, and get tokens for
service-to-service calls.

```slang
import "oidc";

let pr = oidc.discover("https://accounts.google.com", deadline);
guard let provider = pr else { return err("no provider"); }
let o = oidc.client(provider, client_id, client_secret, "https://app.example/callback");

// 1. send the browser off; keep state, nonce and pk.verifier in the session
let pk = oidc.pkce() ?? fail();
let state = oidc.random_token() ?? "";
let nonce = oidc.random_token() ?? "";
redirect(oidc.authorize_url(o, ["openid", "email"], state, nonce, pk));

// 2. on the callback, after checking state: trade the code
let tr = oidc.exchange(o, code, pk.verifier, deadline);
guard let tokens = tr else { return err("sign-in failed"); }
let cr = oidc.verify_id_token(o, tokens.id_token, nonce, deadline);
guard let who = cr else { return err("bad ID token"); }     // who.sub, who.email
```

`discover` checks that the document's issuer is the one asked for and
that the endpoints are HTTPS. `exchange`, `refresh` and
`client_credentials` authenticate with `client_secret_basic`.
`verify_id_token` follows OpenID Connect Core 3.1.3.7:

- the signature is checked against the provider's published keys, RS256
  or ES256 only (`none` and HMAC are refused);
- the issuer, the audience (and `azp` when there are several), expiry
  with a minute of leeway, and the nonce are checked.

Keys are cached by `kid` and refetched, at most once a minute, when a
token names one not seen yet. `Claims.raw` holds every claim.
#### `acme`

Certificates from Let's Encrypt or any ACME CA (RFC 8555), obtained and
renewed by the program itself with http-01 challenges.

```slang
import "acme";
import "crypto";

let store = acme.challenges();
// in the port-80 handler: answer acme.http01(store, path) when it is some(body)

let key = crypto.ecdsa_p256_generate() ?? b"";      // keep it: it is the account
let ar = acme.account(acme.LETSENCRYPT, key, ["mailto:ops@example.com"], deadline);
guard let acct = ar else { return err("acme account"); }
let cr = acme.obtain(acct, store, ["example.com", "www.example.com"], deadline);
guard let cert = cr else { return err("acme order"); }
// cert.chain_pem and cert.key_pem: serve them with net.tls_ctx_add_sni
if acme.renew_due(cert.chain_pem, 30) { /* obtain again */ }
```

- `account` registers (or finds) the account for a P-256 key and agrees
  to the CA's terms.
- `obtain` orders the names, publishes each http-01 key authorization in
  the store while the CA checks it, finalizes with a CSR for a fresh
  P-256 key, and downloads the chain.
- Requests are JWS-signed (ES256) with the replay-nonce protocol, and
  retried once on `badNonce`.
- `LETSENCRYPT_STAGING` is for trying it out without production rate
  limits.
#### `lease`

Leases and leader election: one process at a time holds a named lease,
for running a scheduled job once across replicas, or for electing one
leader.

```slang
import "lease";

let e = lease.elector("jobs:nightly-report", 10000);   // a 10 s lease
// every ~3 seconds:
if lease.elect(e, redis_conn, deadline) ?? false {
    // leading: pass lease.fence(e) with the writes made, so storage can
    // refuse a stale leader's late ones
}
```

- **Redis:** `redis_acquire(conn, name, ttl_ms, deadline)` is
  `SET name token NX PX ttl`. `redis_renew` and `redis_release` are
  scripts that check the token first, so a process can never renew or
  release a lease it lost. Each acquisition takes a fencing token
  (`INCR name:fence`) that only grows: a leader that stalled past its
  lease and wakes up still believing it leads carries an older fence
  than the real leader, and storage that checks fences refuses it. A
  lease is safe to act on while `remaining_ms(l) > 0`.
- **Leader election:** `elector(name, ttl_ms)`, `elect` (renew while
  leading, try to acquire otherwise), `leading`, `fence` and `resign`,
  which hands over at once instead of after the ttl.
- **Postgres:** `pg_try_lock` and `pg_unlock` are session advisory
  locks on `key_of(name)`. They are held while the connection lives, so
  use a connection of its own, never a pooled one.
#### `balance`

Client-side load balancing: pick a backend per request, spread load,
steer away from slow backends and stop sending to failing ones.

```slang
import "balance";
import "time";

let lb = balance.new(["10.0.0.1:8080", "10.0.0.2:8080"], balance.P2C);
let pr = balance.pick(lb, "");
guard let p = pr else { return err("no backend up"); }
let t0 = time.mono();
let r = call(p.addr);
let worked = false;
if let _v = r { worked = true; }
balance.done(lb, p, worked, (time.mono() - t0) as int);
```

| Strategy | Picks |
|---|---|
| `ROUND_ROBIN` | each backend in turn |
| `RANDOM` | uniformly at random |
| `LEAST` | the fewest requests in flight |
| `P2C` | two at random, the one with fewer in flight, then the lower latency (an EWMA): nearly `LEAST`'s spread without herding every client onto one backend |
| `HASH` | the backend a key maps to (rendezvous hashing via `math/shard`), and the key's next backend while that one is ejected |

A backend that fails `eject_after` times in a row (5) is ejected for
`eject_ns` (10 s), doubling for each ejection in a row up to
`eject_max_ns` (5 minutes); a success resets it. `set_backends` replaces
the list from service discovery and keeps the state of backends that
stay. `status` reports each backend.
#### `memcache`

A memcached client over the text protocol, across one or more servers.

```slang
import "memcache";

let mc = memcache.new(["cache-1:11211", "cache-2:11211"]);
memcache.set(mc, "user:42", to_bytes(body), 300, deadline);   // 5 minutes
guard let found = memcache.get(mc, "user:42", deadline) else |e| { return err(e); }  // I/O error
if let v = found { use(v); } else { /* a miss */ }
```

The client has `get`, `gets` (with the cas token), `get_multi` (one
request per server), `set`, `add`, `replace`, `cas`, `delete`, `incr`,
`decr`, `touch` and `close`. Keys spread over servers by rendezvous
hashing, so adding or removing a server moves only its share. Up to
`max_idle` connections per server are kept and reused, and a connection
that saw any error is closed rather than reused. Keys are checked (1 to
250 bytes, no spaces or control characters) and values are limited to
`max_value` (1 MB, memcached's default item size).
#### `envelope`

Envelope encryption for stored data: each value gets its own random data
key, stored wrapped by a key-encryption key named by an id. Rotating the
key-encryption key then rewrites a few dozen bytes per value, not the
value, and old keys can stay for reading.

```slang
import "envelope";

let kr = envelope.keyring();
envelope.add_key(kr, "2026-11", key_from_kms);         // 32 bytes
let box = envelope.seal(kr, to_bytes(ssn), to_bytes("user:42"));
let back = envelope.open(kr, box ?? b"", to_bytes("user:42"));

envelope.add_key(kr, "2027-01", next_key);              // now the sealing key
let moved = envelope.rewrap(kr, box ?? b"");            // value untouched
```

Both layers are AES-256-GCM through `crypto.seal`, so nonces are always
fresh. The aad binds a value to its context, so a box sealed for
`"user:42"` will not open as `"user:43"`. The wrapped data key is bound
to its key id. `key_id(box)` says which key sealed a box, `use_key`
picks the sealing key, and `remove_key` drops an old one (never the
current one).
#### `otp`

One-time passwords for two-factor sign-in: HOTP (RFC 4226) and TOTP
(RFC 6238), the codes authenticator apps show.

```slang
import "otp";

// enrolment: keep the secret, show the URI as a QR code
let secret = otp.new_secret() ?? b"";
let uri = otp.uri(secret, "Acme", "ada@example.com", otp.totp_options());

// sign-in: accept each code once
let matched = otp.verify_totp(secret, code, now_unix_secs, otp.totp_options());
guard let step = matched else { return deny(); }
if step <= user.last_otp_step { return deny(); }   // a replay
user.last_otp_step = step;
```

`totp_options()` gives 6 digits, 30-second steps, one step of skew either
side, and SHA-1 (what apps assume; `"SHA256"` and `"SHA512"` also work).
`verify_totp` compares in constant time and returns the time step that
matched, so a code cannot be used twice: within its 30 seconds it is
otherwise valid for anyone who saw it. There are also `hotp`, `totp`,
`verify_hotp` (with a look-ahead window), `parse_secret` (base32 as apps
show it) and `new_secret` (160 random bits). Checked against both RFCs'
test vectors.
#### `idempotency` and `outbox`

Two patterns for doing a thing exactly once in effect.

**Idempotency keys** (the `Idempotency-Key` header): a retried request
with the same key gets the first one's response instead of running
twice.

```slang
import "idempotency";

let br = idempotency.begin(redis_conn, key, request_fingerprint, 30000, deadline);
guard let b = br else { return unavailable(); }
if b.state == idempotency.DONE { return replay(b.response); }
if b.state == idempotency.IN_PROGRESS { return conflict(); }          // 409
if b.state == idempotency.MISMATCH { return unprocessable(); }        // 422
let resp = handle();                                                  // NEW: run it
idempotency.complete(redis_conn, key, b, resp, 86400000, deadline);   // keep a day
```

The reservation is one atomic `SET NX`, so two copies of a request
arriving together cannot both run. It expires after `lock_ms` if the
process dies, so the key does not stay stuck. `complete` and `abandon`
act only on the caller's own reservation, and the fingerprint catches a
key reused for a different request.

**The transactional outbox:** write an event in the same Postgres
transaction as the change it describes, and let a relay publish it.
The event goes out if and only if the change commits.

```slang
import "outbox";

pg.exec(conn, outbox.schema(), deadline);                  // in a migration
// inside the business transaction:
outbox.add(conn, "orders.created", payload, deadline);
// in a relay task, in a loop (publish is fn(outbox.Message) -> bool):
let n = outbox.relay(conn, 100, publish_to_kafka, deadline);
```

`relay` claims a batch with `FOR UPDATE SKIP LOCKED`, so several relays
can share the table. Published rows are deleted, and failed ones are
retried after 2, 4, 8, ... seconds (at most an hour). Delivery is at
least once, so consumers should be idempotent too.
#### `msgpack` and `cbor`

MessagePack and CBOR (RFC 8949), the two common binary forms of JSON's
data model, with binary strings added. CBOR also has tags; COSE,
WebAuthn and CWT are built on it.

```slang
import "cbor";
import "msgpack";

// streaming: nothing allocated but the output
let w = msgpack.writer();
msgpack.write_map(w, 1);
msgpack.write_str(w, "id");
msgpack.write_int(w, 42);
let data = msgpack.finish(w);

let r = msgpack.reader(data);
let pairs = msgpack.read_map(r) ?? 0;
let key = msgpack.read_str(r) ?? "";
let id = msgpack.read_int(r) ?? 0;

// or as a tree
let v = cbor.decode(bytes_in) ?? cbor.null_value();
let temp = cbor.get(v, "temp");
```

- **Writers** (`write_int`, `write_str`/`write_text`, `write_bin`/
  `write_bytes`, `write_float`, `write_array`, `write_map`, and so on)
  always use the shortest form. CBOR writes a float in the smallest of
  half, single or double precision that holds it exactly, its preferred
  serialization. MessagePack has `write_ext` and `write_timestamp`; CBOR
  has `write_tag`.
- **Readers** read one value at a time (`peek`/`peek_major` says what
  comes next) and `skip` past what is not needed. CBOR reads
  indefinite-length strings and containers (`-1` from `read_array` /
  `read_map`, then items until `at_break`).
- **Values:** `decode`/`encode` and `read_value`/`write_value` work on a
  `Value` tree; `get(v, key)` finds a map entry.
- **Untrusted input:** every length is checked against the bytes left
  before anything is allocated, so a five-byte "array of 4 billion"
  fails at once. Nesting is limited to `MAX_DEPTH` (512), and CBOR text
  must be UTF-8. Both are checked against the specifications' example
  vectors.
#### `crdt`

Conflict-free replicated data types: state that replicas update on their
own and merge in any order, any number of times, and then agree on.
They suit counters, sets and maps shared between nodes without a
coordinator.

```slang
import "crdt";

let a = crdt.gcounter();
let b = crdt.gcounter();
crdt.gc_inc(a, "node-a", 3);
crdt.gc_inc(b, "node-b", 4);
crdt.gc_merge(a, b);
crdt.gc_value(a)            // 7, on whichever node merges both
```

- `gcounter` (grow-only) and `pncounter` (up and down).
- `orset`: a set where an add the remover had not seen survives the
  remove. It is the optimized OR-set, with no tombstones: its size follows
  the elements present plus one counter per node, however many adds and
  removes it has seen.
- `lwwmap`: last writer wins per key, by timestamp, with ties going to
  the larger node id so every replica picks the same winner. Deletes
  are tombstones; `map_compact` drops old ones once every replica is
  known to have merged past them.

Each node passes its own id with its updates. The state is plain data, so
`json.encode`/`json.decode` ship it.
#### `singleflight`

Concurrent identical calls share one execution: while a call for a key
is running, more calls for that key wait for its answer instead of
running again. It is the cure for a cache stampede, where a popular key
expires and a thousand requests reach the database at once.

```slang
import "singleflight";

fn load_user(id: str, deadline: until) -> result[User, str] { ... }

let users = singleflight.group(load_user);     // one group per loader
let r = singleflight.call(users, "user:" + id, id, deadline);
```

The first caller for a key runs the function; the others get its result
or its error. A call that panics answers every waiter with an error.
Waiters wait for the running call, which ends at the first caller's
deadline, not theirs. `forget(g, key)` makes the next call run anew, and
`runs`/`joins` count calls that ran and calls that shared.
#### `resilience`

Ways to fail well under load, each safe to share between tasks.

```slang
import "resilience";

let b = resilience.breaker(resilience.breaker_options());
if resilience.allow(b) {
    let r = call_upstream();
    let worked = false;
    if let _v = r { worked = true; }
    resilience.record(b, worked);
}

let per_ip = resilience.gcra(100.0, 20);        // 100/s per key, bursts of 20
let d = resilience.gcra_allow(per_ip, client_ip);
if !d.allowed { /* 429 with Retry-After from d.retry_after_ns */ }
```

- **Circuit breaker:** `breaker(o)`, `allow`, `record`. It opens when
  failures reach `failure_ratio` of the last `window` calls (once
  `min_calls` have been seen), refuses calls for `open_ns`, then lets
  `probes` trial calls through: that many successes close it, one failure
  opens it again. `breaker_state` and `trips` report it.
- **Bulkhead:** `bulkhead(limit)`, `try_enter`, `leave`. At most `limit`
  calls at once; the rest are turned away at once rather than queued.
- **Retry budget:** `retry_budget(ratio, min_per_sec)`. Each request
  `deposit`s `ratio` of a retry and each retry (`can_retry`) takes one,
  so retries cannot multiply the load in an outage.
- **Retry:** `retry(f, arg, options, budget, rng, deadline)` calls
  `f(arg, deadline)` with full-jitter backoff until it succeeds, the
  attempts run out, the budget refuses, or the deadline passes. An error
  starting with `"permanent:"` is not retried.
- **Token bucket:** `token_bucket(rate, burst)`, `take`, `take_n`,
  `wait_ns`.
- **Keyed GCRA:** `gcra(rate, burst)` and `gcra_allow(g, key)` give a
  `Decision` with `allowed`, `retry_after_ns` and `remaining`. State is
  one int per key; keys whose bucket is full again are dropped as the map
  grows, so memory follows the keys active within one burst period.
- **Hedging:** `hedge(f, arg, delay_ns, deadline)` calls `f` and, if it
  has not answered within `delay_ns`, calls it again and returns the
  first success. Use it for idempotent reads only. The slower call runs
  to its end in the background.
#### `multipart`

`multipart/form-data` (RFC 7578), the body of HTML file uploads, read as a
stream so a large upload never has to fit in memory.

```slang
import "multipart";

let b = multipart.boundary_of(content_type) ?? "";
let p = multipart.parser(b);
// as each chunk of the body arrives:
let er = multipart.feed(p, chunk);
guard let evs = er else { return bad_request(); }
for e in evs {
    if e.kind == multipart.PART { /* e.part.name, filename, content_type */ }
    else if e.kind == multipart.DATA { /* the next e.data bytes of the part */ }
    else if e.kind == multipart.PART_END { /* the part is complete */ }
}
// when the body ends: multipart.finish(p) is an error if it was cut short
```

Part data comes out as it arrives; the parser holds back only the bytes
that could start a boundary. Part headers are limited to
`max_header_bytes` (8 KB) and parts to `max_parts` (1000). `filename*`
(RFC 5987) is decoded. `parse(body, boundary)` reads a body already in
memory. `body(boundary)`, `add_field`, `add_file`, `close` and
`content_type` build one for an upload.

#### `sse`

Server-Sent Events: a server pushing events to a browser's `EventSource`
over one long response, and a client reading such a stream.

```slang
import "sse";

// server, on a link after reading the request
c.send_bytes(sse.head(), deadline);
c.send_bytes(sse.event("tick", "{\"n\":1}", "1"), deadline);
c.send_bytes(sse.comment("keep-alive"), deadline);     // every ~15 seconds

// client
let p = sse.parser();
for e in sse.feed(p, chunk) { println(e.kind + ": " + e.data); }
```

`head()` sends no Content-Length (the stream ends when the server closes
the connection) and tells buffering proxies not to hold events back.
`event` splits multi-line data into data lines. The parser follows the
HTML specification: CR, LF and CRLF line endings even when split between
chunks, the last event id (for `Last-Event-ID` on reconnect), `retry_ms`,
comments, and a leading byte-order mark.
#### `smtp`

Sending mail: an SMTP client (RFC 5321) with STARTTLS or implicit TLS and
AUTH PLAIN, and a MIME builder for text, HTML and attachments.

```slang
import "proc";
import "smtp";

let cfg = smtp.config("smtp.example.com", 587);      // STARTTLS on 587
cfg.username = "app@example.com";
cfg.password = proc.getenv("SMTP_PASSWORD") ?? "";
let m = smtp.message("App <app@example.com>", ["ada@example.com"], "Welcome");
m.text = "Hello Ada";
m.html = "<p>Hello <b>Ada</b></p>";
let r = smtp.send(cfg, m, deadline);
```

- `config(host, port)` uses STARTTLS, or implicit TLS on port 465. A
  server that does not offer STARTTLS is refused before any password is
  sent; `security: "none"` is for a local relay only.
- A `Message` has `from`, `to`, `cc`, `bcc` (sent to, never shown),
  `reply_to`, `subject`, `text`, `html`, `attachments` and extra
  `headers`. Text and HTML go in `multipart/alternative`, and
  attachments make it `multipart/mixed`. Parts are base64 in 76-column
  lines, and non-ASCII names and subjects use RFC 2047 encoded words.
- `build(m)` gives the message bytes, and `send_raw` sends prepared
  ones. Lines starting with `.` are dot-stuffed. A CR or LF in a header
  value is replaced, so a subject cannot add headers.
#### `trace`

Distributed tracing: spans with W3C trace context propagation
(`traceparent`), exported to an OpenTelemetry collector over OTLP/HTTP
with JSON bodies.

```slang
import "trace";

let t = trace.tracer("checkout", "http://otel-collector:4318");

// a request came in: continue the caller's trace if it sent one
let parent = trace.parse_traceparent(incoming_traceparent);
let span = trace.start(t, "POST /orders", parent);
trace.set_str(span, "http.route", "/orders");
let db = trace.child(span, "insert order");
trace.end(db);
outgoing_headers["traceparent"] = trace.traceparent(span);   // to the next service
trace.end(span);
```

- `start(t, name, parent)` starts a span: a child of a caller's context
  (from `parse_traceparent`, which refuses malformed values per the W3C
  spec) or the root of a new trace. `child(span, name)` nests one.
- `set_str`, `set_int`, `set_float`, `set_bool`, `set_kind`, `set_error`
  and `set_ok` describe it; `end` queues it for export.
- Ended spans are sent in batches by a background task: when
  `max_batch` are queued, and every `flush_ns` otherwise. The queue is
  bounded by `max_queue`; spans past it, or lost in a failed send, are
  counted in `counts(t).dropped`, so a dead collector costs bounded
  memory. `flush(t, deadline)` sends now.
- `sample_ratio` decides new traces; a continued trace follows the
  caller's sampled flag. An unsampled span records nothing.
- A tracer with endpoint `""` sends nothing and keeps spans for
  `drain(t)`, for tests.
#### `metrics`

Prometheus metrics: counters, gauges and histograms with labels, and the
text exposition format a Prometheus server scrapes.

```slang
import "metrics";

let reg = metrics.registry();
let reqs = metrics.counter(reg, "http_requests_total", "Requests served.",
                           ["method", "code"]);
let lat = metrics.histogram(reg, "http_request_duration_seconds",
                            "Request latency.", ["route"],
                            metrics.default_buckets());

metrics.inc(metrics.with(reqs, ["GET", "200"]));
let users = metrics.with(lat, ["/users"]);   // keep it: no lookup per update
metrics.observe(users, 0.012);

// GET /metrics: answer metrics.expose(reg), Content-Type metrics.CONTENT_TYPE
```

- `counter` (`inc`, `add`; a decrease panics), `gauge` (`set`, `add`,
  `inc`, `dec`) and `histogram` (`observe`) register a family by name;
  `with(family, label_values)` gives a series. Keeping the series makes
  an update one lock, with no label lookup. `remove` drops a series whose
  label value will not come back, so memory does not grow without bound.
- Histograms are classic fixed-bucket ones, which Prometheus scrapes:
  a few ints a series and a binary search per observation.
  `default_buckets()` are Prometheus's latency buckets in seconds;
  `exponential_buckets(start, factor, count)` makes others.
- `expose(reg)` sorts families and series, so two scrapes of an idle
  program are identical. Names and label names are checked at
  registration, and label values and help text are escaped.
#### `proxyproto`

The PROXY protocol, versions 1 and 2: the header HAProxy, AWS NLB and
other balancers put in front of a connection so the server sees the
real client address instead of the balancer's.

```slang
import "net";
import "proxyproto";
import "time";

guard let h = proxyproto.read_until(fd, until_of(time.mono() + 5000000000)) else |e| { net.close(fd); return; }
println(h.src_addr + ":" + to_str(h.src_port));   // the real client
// h.rest: bytes that came after the header, the start of the stream
```

- `parse(b)` reads a header from the start of `b`: `some(header)`,
  `none` when `b` is a prefix of one and more bytes are needed, or an
  error when `b` is not a PROXY header. `header.size` is its length.
- `read_until(fd, deadline)` reads one off a socket and keeps any bytes
  that arrived after it in `header.rest`.
- A `Header` has `version`, `family` (`tcp4`, `tcp6`, `udp4`, `udp6`,
  `unix`, `unknown`), the source and destination addresses and ports, and
  v2's `tlvs` (`kind`, `value`): ALPN, the TLS server name (0x02), AWS's
  VPC endpoint id (0xEA) and so on. `local` is true for a v2 LOCAL
  header, a balancer's health check, which carries no addresses.
- `encode_v1(h)` and `encode_v2(h)` build headers, for a proxy written
  in slang or a test. IPv6 addresses are printed in RFC 5952 form.

The header is only bytes the peer sent. Require it on a listener that
only the balancer can reach, or check the peer address first: otherwise
any client can claim any address. The header comes before any TLS
handshake, and `net.tls_accept` does its own accept on the listener, so
a PROXY header in front of TLS needs a server-side TLS upgrade of an
accepted fd, which `net` does not have yet.
#### `protobuf`

The Protocol Buffers wire format, written and read field by field
without generated code: for talking to a gRPC or protobuf service whose
messages are few, or for building a codec on top.

```slang
import "protobuf";

// message User { int64 id = 1; string name = 2; repeated sint32 deltas = 3; }
let w = protobuf.writer();
protobuf.write_int64(w, 1, 42);
protobuf.write_string(w, 2, "ada");
protobuf.write_packed_sint(w, 3, [-1, 5, -9]);
let data = protobuf.finish(w);

let r = protobuf.reader(data);
while protobuf.more(r) {
    let fr = protobuf.next(r);              // field number and wire type
    guard let f = fr else { break; }
    if f.num == 2 {
        name = protobuf.read_string(r) ?? "";
    } else {
        protobuf.skip(r, f.wire);           // a field this reader does not use
    }
}
```

There are writers for every scalar type (`write_int64`,
`write_uint64`, `write_sint` with zigzag, `write_bool`, `write_fixed64`,
`write_fixed32`, `write_double`, `write_float`), plus `write_bytes`,
`write_string` and packed repeated fields. A nested message is its own
`Writer`, passed to `write_bytes`. The readers mirror them;
`read_packed_*` also accept an unpacked element, as parsers must. Lengths
are checked against the input and varints against their ten-byte limit.
Groups (wire types 3 and 4) are not read.
#### `pool`

A bounded pool of connections (or any costly resource) shared by many
tasks, for clients that have no pool of their own. It is the design of
`pg`'s and `mysql`'s pools, made generic over the connection type.

```slang
import "net";
import "pool";

fn dial_cache(deadline: until) -> result[i32, str] {
    return net.dial_until("cache.internal", 11211, deadline);
}
fn close_cache(fd: i32) { net.close(fd); }
fn alive(fd: i32) -> bool { return net.idle_alive(fd); }

let p = pool.new(pool.options(64), dial_cache, close_cache, alive);
guard let lease = pool.acquire(p, deadline) else |e| { return; }   // "timeout"
let _s = net.send(lease.v, b"version\r\n");
pool.release(p, lease);        // pool.discard(p, lease) if it broke
```

- `acquire` hands out an idle connection, dials one while fewer than
  `max_open` are open, or waits. Waiting is first come, first served: a
  release goes straight to the task that has waited longest, which wakes
  once, so the slowest waiter's latency is its place in the queue.
- An idle connection is probed (the `probe` function) before reuse only
  after `probe_after` idle, 1 s by default; one released moments ago is
  handed out as is.
- `options(max_open)` also sets `max_idle` (default `max_open`),
  `idle_timeout` (5 minutes), `max_lifetime` (none; set it behind a
  balancer so new connections reach new backends) and `probe_after`.
- `stats(p)`: open, idle and waiting now; dials, reuses, waits, total
  and longest wait, and timeouts.
- `close(p)` closes idle connections and fails waiters; leased ones close
  as they come back. Releasing a lease twice panics.
#### `webauthn`

Passkeys and security keys for a relying party: WebAuthn registration
and login, checked on the server.

```slang
import "webauthn";

let rp = webauthn.relying_party("example.com", "Example", ["https://example.com"]);

// Registration: send ch.options to the page, keep ch.value in the session.
guard let ch = webauthn.begin_registration(rp, user, existing_credentials) else |e| { return fail(e); }
// page: navigator.credentials.create({ publicKey:
//         PublicKeyCredential.parseCreationOptionsFromJSON(options) }),
//       then POST JSON.stringify(credential)
guard let cred = webauthn.finish_registration(rp, ch.value, posted_json) else |e| { return fail(e); }   // store cred

// Login: the same shape.
let lc = webauthn.begin_login(rp, []);          // [] lets the user pick any passkey
let id = webauthn.login_credential_id(posted_json) ?? b"";   // look up the stored credential
guard let login = webauthn.finish_login(rp, challenge, stored, posted_json) else |e| { return fail(e); }
stored.sign_count = login.sign_count;           // and store it back
```

What `finish_registration` and `finish_login` check:

- **Client data:** the type, the challenge, and that the origin is one of
  `rp.origins`. Cross-origin iframe requests are refused.
- **Authenticator data:** the RP ID hash and the user-present flag, and the
  user-verified flag when `rp.user_verification` is `"required"`.
  Trailing or malformed data is refused.
- **Signature:** ES256 (P-256, from DER), EdDSA (Ed25519) or RS256, with
  RSA keys at least 2048 bits. The options offer these three.
- **Counter:** for an authenticator that keeps one, the signature counter
  must have gone up. A counter that did not is reported as a possible
  cloned authenticator.

A `Credential` holds the id, the COSE public key, the algorithm, the
counter, the AAGUID, and the backup flags (`backup_eligible`, set on a
syncable passkey).

`Login.user_handle` is the `User.id` a passkey keeps. When it is not
empty, the caller must check that it names the account the credential
belongs to. Challenges are 32 random bytes; keep each per session and use
it once.

**Not done, deliberately:** attestation is not verified. The options ask
for `"none"`, and whatever format arrives is recorded in
`Credential.format` and trusted no further. There is no metadata-service
lookup by AAGUID.
#### `dns`

A DNS client over the wire: A, AAAA, CNAME, MX, TXT, SRV, NS and PTR
lookups, with `/etc/resolv.conf`, `/etc/hosts`, search domains, a TTL
cache and a deadline on every call.

```slang
import "dns";

let r = dns.system_resolver();                     // resolv.conf + hosts, read once
let ips = dns.lookup_ip(r, "api.example.com", deadline);   // IPv4 first, then IPv6
let mx = dns.lookup_mx(r, "example.com", deadline);        // by preference
let srv = dns.lookup_srv(r, "_imap._tcp.example.com", deadline);
guard let found = ips else |e| {
    if e == "no such host" { /* NXDOMAIN, after every search domain */ }
    return;
}
```

`net.dial` and `net.tls_dial` already resolve over the reactor with the
shared runtime cache; use `dns` when you want custom resolver settings,
multiple record types, or `dns.dial_until(r, host, port, deadline)` (which
runs RFC 8305 Happy Eyeballs against a specific `dns.Resolver`). A
and AAAA go out at once. Each try gets the configured per-try timeout or
what is left of the caller's deadline, whichever is sooner, so a silent
server costs one try and the next server answers.

- **Transport.** UDP with EDNS0 (1232-byte answers), and TCP when an answer
  comes back truncated.
- **Spoofing.** Each query has a random id and a fresh socket, so a random
  source port. A reply counts only if it comes from the server asked and
  carries the id and question that were sent; anything else is ignored.
- **Failures.** SERVFAIL, REFUSED and errors move on to the next server;
  `options rotate` spreads queries over them.
- **Cache.** Answers are kept for their TTL, at most `max_ttl` (an hour).
  NXDOMAIN and empty answers are kept for the zone's negative TTL (the
  SOA's, RFC 2308), and not at all without one. The cache holds at most
  `max_entries` (10,000).
- **Names.** Search domains and `ndots` work as in glibc. CNAME chains are
  followed, inside an answer or with a new query, up to 8 hops.
  `localhost` is the loopback addresses (RFC 6761), and an IP literal is
  itself.

`dns.exchange(server, name, type, deadline)` sends one query, and
`dns.encode` / `dns.decode` build and read messages, for a server or a
test's fake one. `parse_ip`, `format_ip` (RFC 5952) and `reverse_name`
handle addresses.

**Not done, deliberately:** no DNSSEC validation, no DNS over TLS or
HTTPS, and no single-flight for identical lookups in flight.

#### `context`

Cancellation and deadlines that flow from a request through everything
it starts, so one timeout or one cancel stops all the work under it.

```slang
import "context";
import "net";

let req = context.with_timeout(context.background(), 2000000000);  // 2 s
let db = context.with_cancel(req);          // ends when req ends
context.watch_fd(db, fd);                   // a cancel closes fd
let rr = net.recv_until(fd, 4096, context.deadline(db));
context.cancel(req, "client went away");    // ends req and db
println(context.cause(db) ?? "live");       // "client went away"
context.release(db);
```

- `background()` is the root. `with_cancel(parent)`,
  `with_timeout(parent, ns)` and `with_deadline_at(parent, mono_ns)` make
  children; a child's deadline is the earlier of its own and its
  parent's, and cancelling a context cancels everything made from it.
- `deadline(c)` is an `until` for any API that waits; `remaining(c)` is
  the nanoseconds left (-1 without a deadline), for a timeout another
  protocol carries.
- `cancel(c, reason)` (the first reason wins) and `release(c)`, for a
  context whose work is done. Call one of them, as with Go's contexts:
  until then a child stays in its parent's list.
- `is_done(c)` and `cause(c)`: the cancel reason, `"deadline exceeded"`,
  or `none` while live.
- `watch_fd(c, fd)` closes `fd` on cancel, waking a task parked on it
  with `"closed"`; `unwatch_fd` before closing it yourself. `done_chan(c)`
  is closed on cancel, for a `select`.

There are no timers: a deadline passing does not close watched fds. The
operations given `deadline(c)` end at it on their own.

#### `websocket`

A WebSocket client (RFC 6455) over `ws://` and `wss://`, with
permessage-deflate (RFC 7692) when asked for. In the Autobahn
TestSuite's client run (`tests/live/websocket`, 517 cases), 440 cases
are OK, 3 INFORMATIONAL and 2 NON-STRICT, with no failures. The NON-STRICT
two are invalid UTF-8 inside one frame, caught when the frame is whole
rather than byte by byte. The 72 UNIMPLEMENTED are window-size variants
of permessage-deflate this client does not offer.

```slang
import "websocket";

let o = websocket.options();
o.protocols = ["v2.chat"];                       // offered; Conn.protocol is the server's pick
o.headers = ["Authorization: Bearer " + token];
o.ping_every = 20000000000;                      // keepalive: a ping every 20 s
o.compress = true;                               // permessage-deflate
guard let ws = websocket.dial_with("wss://example.com/live", o, deadline) else |e| { panic(e); }

websocket.send_text(ws, "{\"subscribe\":\"prices\"}", deadline);
websocket.send_binary(ws, frame, deadline);
guard let got = websocket.recv(ws, deadline) else |e| { panic(e); }   // result[opt[Message], str]; none: the deadline passed
guard let m = got else { return; }
if m.kind == websocket.Kind.Text { handle(websocket.text(m)); }
websocket.close(ws, 1000, "bye", deadline);      // the close handshake
```

`recv` returns `Text`, `Binary` or `Close` messages, reassembled from
their fragments. It answers pings and consumes pongs as they arrive, and
answers the server's close before returning it. A deadline that passes
loses nothing: the next `recv` carries on, even partway through a frame.
One task reads at a time; any number may send, and a send is one whole
frame written under a lock, so frames from different tasks never
interleave.

**What it refuses.** Masked or reserved-bit frames, unknown opcodes,
fragmented or oversized control frames, lengths not in their shortest
form, continuations with nothing to continue, text that is not UTF-8
(checked per fragment as it arrives), close codes a peer may not send,
and messages over `max_message` (32 MiB by default, counted after
inflation, so a compression bomb is cut off). Each fails the connection
with the matching close code (1002, 1007, 1009). In the handshake: a
wrong `Sec-WebSocket-Accept`, a subprotocol or extension that was not
offered, and redirects. A redirect would send the handshake, and any
credentials in it, somewhere the caller did not name.

**Keepalive.** With `ping_every` set, a ping goes out each interval and a
connection whose ping goes a whole interval unanswered is closed;
`recv` then reports why. Pongs arrive through `recv`, so a connection
nobody reads cannot keep itself alive.

**Compression** is offered without context takeover in either direction.
The server must accept `server_no_context_takeover`, so each message it
sends inflates on its own. Each message this client sends is compressed
on its own too, as a sync-flushed stream with no final block
(`compress.deflate_raw_flush`), which a server keeping one decompressor
for the whole connection reads correctly. No 32 KiB window per direction
stays alive between messages. A message is sent compressed only when
that makes it smaller.

**Text with U+0000.** A `str` cannot hold a zero byte, so
`websocket.text(m)` gives each one as U+FFFD. `m.data` holds every byte,
and `send_text_bytes` sends one.

Frames are masked with keys drawn from a 4 KiB pool of `crypto.rand`
bytes, refilled as it empties. A frame is built in one allocation by
`encoding.xor_mask`. Large frames are read in chunks and joined once.

#### `c`

`import "c";` has what bindings to a C library need to read what C hands back
(see C interop for `extern struct` and `ptr[T]`):

| Function | What it does |
|---|---|
| `c.str(p) -> opt[str]` | copies the C string at `p`; `none` for NULL. For a char array in a struct, `c.str(&mut u.name)`, it also stops at the array's end |
| `c.take_str(p) -> opt[str]` | the same, then frees `p` with C's `free` |
| `c.bytes(p, n) -> bytes` | copies `n` bytes from `p` |
| `c.zero() -> T` | an extern struct with every byte zero, its type taken from the context: `let t: Timeval = c.zero();` |
| `c.alloc() -> ptr[T]` | the same in C's heap, for C to keep; `let p: ptr[Timeval] = c.alloc();` |
| `c.free(p)` | C's `free` |
| `c.size_of(v) -> int` | the size of `v`'s type in C |
| `c.hold(x) -> rawptr` | keeps `x` alive and gives a handle to it, for C's `void *` argument. `x` is a gc struct, list, map, channel, mutex, `str` or `bytes` |
| `c.get(h) -> T` | the value behind a handle: `let r: Rows = c.get(ctx);`. A handle that was dropped, or holds another type, panics |
| `c.drop(h)` | ends the handle |

#### `compress`

gzip, zlib and raw DEFLATE, over zlib (`-lz`, added only when a program
imports `compress`).

```slang
import "compress";

guard let gz = compress.gzip(body) else |e| { log.error(e); return; }

// decompression ALWAYS takes a ceiling -- see below
guard let plain = compress.gunzip(payload, 4194304) else |e| {   // 4 MiB
    log.warn("rejected: " + e);                     // names the limit
    return;
}
```

| Function | Signature |
|---|---|
| `compress.gzip` | `(b: bytes) -> result[bytes, str]` |
| `compress.gzip_level` | `(b: bytes, level: int) -> result[bytes, str]` |
| `compress.gunzip` | `(b: bytes, max_out: int) -> result[bytes, str]` |
| `compress.deflate` | `(b: bytes) -> result[bytes, str]` |
| `compress.inflate` | `(b: bytes, max_out: int) -> result[bytes, str]` |
| `compress.deflate_raw` | `(b: bytes) -> result[bytes, str]` |
| `compress.deflate_raw_flush` | `(b: bytes) -> result[bytes, str]` (ends in a sync flush, no final block: RFC 7692) |
| `compress.inflate_raw` | `(b: bytes, max_out: int) -> result[bytes, str]` |
| `compress.crc32` | `(b: bytes) -> int` (the zip, gzip and PNG CRC-32) |
| `compress.crc32_update` | `(crc: int, b: bytes) -> int` (continue one over pieces) |

**Decompression takes a mandatory output limit.** `max_out` is a
required argument, not an optional one with a generous default. The
expansion ratio is unbounded — 65 KB of gzip holds 64 MB of output, and
that ratio goes much further — so a program that decompresses anything
it did not itself produce is one hostile input away from the OOM killer.
The ceiling is enforced *before* the allocation that would cross it, not
by inspecting the result afterwards: rejecting a 64 MB bomb at a 1 MB
limit was measured at 5.4 MB peak RSS against a 3.4 MB baseline (Linux). A default here would be a
number nobody chose, applied at every call site that never thought about
it.

**Three containers, because HTTP needs all three.** They are the same
compressed bits under different headers: `gzip` (RFC 1952) is what
servers send; `zlib` (RFC 1950) is what the `deflate` content-coding is
*supposed* to mean; raw (RFC 1951, no header) is what the servers that
get it wrong send instead — which is why `inflate_raw` exists rather
than being a purist's omission. They are not interchangeable, and each
decoder says so rather than producing garbage.

**Backed by zlib rather than written here**, unlike `regex`. That
package was written in-house because a backtracking engine has a
catastrophic input class and being immune to it by construction was the
point. DEFLATE has no equivalent argument — what it has is thirty years
of hostile input and a reference implementation on every platform slang
targets. A hand-written inflate would be a memory-safety surface with no
upside, since every bug in one is a buffer overrun driven by
attacker-controlled input.

#### `math`

Constants, float functions, rounding, and checked integer arithmetic,
compiled to C's `<math.h>` and compiler builtins: `math.sqrt(x)` is the
instruction, not a call, and no function here is a checkpoint.

```slang
import "math";

let r = math.sqrt(2.0);                  // 1.4142135623730951
let a = math.atan2(1.0, 1.0) * 4.0;      // math.pi
let x = math.clamp(v, 0.0, 1.0);
let n = math.round_to(3.14159, 2);       // 3.14
let i = math.floor_int(f) ?? 0;          // none for NaN, inf, out of range

// One function for every numeric type: T is the arguments' type.
let b: u8 = 250;
let s = math.checked_add(b, 10);         // opt[u8]: none, 260 does not fit
let w = math.saturating_add(b, 10);      // u8 255
let m = math.min(b, 100);                // u8: a literal takes b's type
let total = math.checked_mul(price, qty) ?? 0;   // money: overflow is none

math.div_floor(-7, 2);                   // -4, where -7 / 2 is -3
math.rem_euclid(-7, 3);                  // 2, never negative
math.gcd(48, 18);                        // 6
math.isqrt(99);                          // 9
math.mul_div(a, b, c);                   // a * b / c with no overflow in between
math.popcount(b);                        // 6, on b's own width
math.format_fixed(math.pi, 4);           // "3.1416"
```

**Every numeric argument of a call shares one type, T**, so `math.abs` of
an `i32` is an `i32`, and `math.checked_add` of two `u8`s is an
`opt[u8]`. T is what `a + b` of the arguments would be, except that a
literal takes the other arguments' type (`math.min(b, 100)` is a `u8`)
and must fit it. Float functions make an integer argument `float`;
integer functions reject a float. One name covers all ten numeric types
because slang has no overloading.

- **Constants:** `pi`, `tau`, `e`, `phi`, `sqrt2`, `sqrt3`, `ln2`, `ln10`,
  `log2e`, `log10e`, `inf`, `neg_inf`, `nan`, `max_float`, `min_normal`,
  `min_subnormal`, `epsilon`, `f32_max`, `f32_min_normal`, `f32_epsilon`,
  `max_int`, `min_int`, and `max_`/`min_` of each fixed-width integer.
- **Any number:** `abs`, `min`, `max`, `clamp`, `sign`.
- **Floats:** `is_nan`, `is_inf`, `is_finite`, `is_normal`, `signbit`,
  `copysign`, `nextafter`, `nextup`, `nextdown`, `ulp`, `frexp_mantissa`,
  `frexp_exponent`, `ldexp`, `ilogb`, `float_bits`/`float_from_bits`,
  `f32_bits`/`f32_from_bits`, `total_cmp` (a total order, NaN included),
  `approx_eq(a, b, rel_tol, abs_tol)`.
- **Rounding:** `floor`, `ceil`, `trunc`, `round` (half away from zero),
  `round_even` (half to even), `round_to(x, decimals)`,
  `round_to_multiple`, `fract`; `floor_int`, `ceil_int`, `round_int`,
  `trunc_int` give an `opt[int]`.
- **Powers and logs:** `sqrt`, `cbrt`, `hypot`, `pow`, `powi(x, n)`,
  `fma`, `fmod`, `remainder`, `mod_euclid`, `exp`, `exp2`, `expm1`, `log`,
  `log2`, `log10`, `log1p`, `log_base`.
- **Trigonometry:** `sin` … `atanh`, `atan2`, `to_radians`, `to_degrees`,
  `wrap_angle` (into (-pi, pi]), `sin_pi`/`cos_pi` (exact at integers and
  halves).
- **Special:** `gamma`, `lgamma`, `erf`, `erfc`, `erf_inv`, `beta`,
  `factorial`, `binomial`.
- **Interpolation:** `lerp`, `inverse_lerp`, `remap`, `smoothstep`,
  `smootherstep`.
- **Integers:** `checked_add`/`sub`/`mul`/`div`/`rem`/`neg`/`abs`/`pow`/`shl`
  (an `opt`), `saturating_add`/`sub`/`mul`, `wrapping_add`/`sub`/`mul`/`neg`/`pow`,
  `div_floor`, `div_ceil`, `div_euclid`, `rem_euclid`, `abs_diff`,
  `midpoint`, `isqrt`, `ilog2`, `ilog10`, `is_pow2`, `next_pow2`,
  `align_up`, `align_down`, `gcd`, `lcm`, `mul_div`, `mul_hi`.
- **Bits:** `popcount`, `leading_zeros`, `trailing_zeros`, `bit_len`,
  `rotate_left`, `rotate_right`, `swap_bytes`, `reverse_bits`.
- **Formatting:** `format(x, digits)` (significant digits),
  `format_fixed(x, decimals)`, `format_sci(x, digits)`. These are the
  only functions here that allocate; `format_fixed` rounds an exact tie
  to even, as C's printf does (`format_fixed(2.5, 0)` is `"2"`).

Floats follow IEEE 754: NaN propagates (through `min`, `max` and `clamp`
too), `-0.0` is kept and orders below `0.0`, and no float function
panics. An integer operation that can fail returns an `opt`: overflow, a
zero divisor, `MIN / -1`. `div_floor`, `div_ceil`, `div_euclid` and
`rem_euclid` panic on a zero divisor as `/` does, `isqrt` on a negative
argument, and `align_up`/`align_down` on an alignment that is not a
power of two. Programs link libm (`-lm`) whether or not they import
`math`; on macOS that is libSystem.

`math.mul_mod(a, b, m)` is `(a * b) mod m` with the product held at
twice the width, so modular arithmetic near the type's limit cannot
overflow; `math/numtheory` is built on it.

#### `math/stats`

Statistics over lists of any numeric type, and streaming accumulators
for numbers that never all exist at once. Written in slang over `math`.

```slang
import "math/stats";

let xs = [12.5, 9.0, 14.25, 11.0];
stats.mean(xs);                      // 11.6875
stats.median(xs);                    // 11.75
stats.stddev(xs);                    // sample (n - 1); pstddev is population
stats.quantile(xs, 0.9);             // R type 7 / NumPy's default
stats.correlation(xs, ys);           // Pearson's r; spearman for ranks
let fit = stats.linear_regression(xs, ys);   // fit.slope, fit.intercept, fit.r2, fit.at(x)
let h = stats.histogram(xs, 10);     // h.edges, h.counts

// Streaming, O(1) per value, mergeable across tasks:
let lat = stats.running();           // count, mean, variance, min, max
lat.add(elapsed_ms);
let p = stats.digest();              // quantiles of a stream (t-digest)
p.add(elapsed_ms);
p.quantile(0.99);

stats.normal(100.0, 15.0).cdf(130.0);        // 0.9772498680518208
stats.normal(0.0, 1.0).quantile(0.975);      // 1.9599639845400538
stats.poisson(3.0).pmf(5);
stats.poisson(3.0).sample(rand.new(42));     // an int, replayable
```

- **Center and spread:** `sum` (compensated), `product`, `mean`,
  `weighted_mean`, `geometric_mean`, `harmonic_mean`, `median`, `mode`,
  `min`, `max`, `spread`, `variance`/`pvariance`, `stddev`/`pstddev`,
  `mad`, `zscores`, `skewness`, `kurtosis` (excess).
- **Order:** `quantile`, `percentile`, `quartiles`, `iqr`, `ranks`;
  `sorted_floats` and `quantile_sorted` to sort once and ask many times.
- **Two lists:** `covariance`, `correlation`, `spearman`,
  `linear_regression`.
- **Streaming:** `running()` (Welford), `ewma(alpha)` and
  `ewma_half_life(n)`, `digest()` (a merging t-digest: p99 and p999 stay
  accurate in about 100 centroids). Each has `add`, and `running` and
  `digest` `merge`.
- **Distributions:** `normal`, `log_normal`, `uniform`, `exponential`
  (`pdf`, `cdf`, `quantile`), `poisson` and `binomial` (`pmf`, `cdf`).
  Each has `sample(r)` for a `rand.Rng`, so a simulation or load
  generator replays from one seed: the ziggurat for the normal and the
  exponential, Hörmann's PTRS and BTRS (what numpy and TensorFlow use)
  for the Poisson and binomial once the mean reaches 10, multiplication
  or inversion below. All exact, all O(1) on average.

For experiments, `math/stats` has the tests and planning numbers an A/B
test needs, and the distributions they rest on:

```slang
let t = stats.two_proportion_z(120, 2400, 156, 2380);   // TestResult
t.p_value < 0.05;                                       // B beats A at 5%
stats.wilson(156, 2380, 0.95);                          // Interval { lo, hi }
stats.sample_size_proportions(0.05, 0.06, 0.05, 0.8);   // 8158 per arm
let s = stats.sprt(0.05, 0.06, 0.05, 0.2);
s.add(converted);                    // Decision.Continue until it can stop
```

- **Tests** (two-sided p-values): `two_proportion_z`, `welch_t` (unequal
  variances), `t_test` (one sample), `chi_square_test` (an r x c table of
  counts), `chi_square_fit`.
- **Intervals and planning:** `wilson` (stays in [0, 1], sane at 0 or n
  successes), `mean_interval`, `sample_size_proportions`,
  `power_proportions`, `sample_size_means`.
- **Sequential:** `sprt(p0, p1, alpha, beta)`, Wald's test: `add` or
  `add_n` outcomes and stop at `Decision.AcceptNull` or
  `AcceptAlternative`. Peeking is part of its design, so stopping early
  does not inflate the error rates.
- **Distributions:** `student_t(df)` and `chi_squared(k)` (`pdf`, `cdf`,
  `quantile` to full precision), and the regularized incomplete beta and
  gamma functions under them, `inc_beta` and `inc_gamma`.

A result with no value for its input -- the mean of no numbers, the
variance of one, a correlation with a constant list -- is NaN, which
propagates and tests true with `math.is_nan`; functions that return one
of the elements (`min`, `max`, `mode`) return an `opt` of the element
type. Sums are compensated (Neumaier) and variances are two-pass around
the mean, so neither drifts on long or offset data: `stats.sum([0.1,
0.2, 0.3])` is `0.6`.

#### `math/numtheory`

Modular arithmetic, primes and factorization on `int`, over
`math.mul_mod` so a modulus near 2^62 is as safe as a small one.

```slang
import "math/numtheory";

numtheory.mod_pow(2, 100, 1000000007);       // 976371285
numtheory.mod_inv(3, 7) ?? 0;                // 5
numtheory.is_prime(9223372036854775783);     // true: exact for every int
numtheory.factorize(360);                    // [{p: 2, k: 3}, {p: 3, k: 2}, {p: 5, k: 1}]
numtheory.primes_below(30);                  // [2, 3, 5, 7, 11, 13, 17, 19, 23, 29]
numtheory.crt([2, 3, 2], [3, 5, 7]) ?? -1;   // 23
```

`mod_pow`, `mod_mul`, `mod_inv`, `ext_gcd` (a `Bezout { g, x, y }`),
`is_prime` (deterministic Miller-Rabin with the seven bases proven for
64 bits), `next_prime`, `prev_prime`, `primes_below` (a sieve over the
odd numbers), `factorize` (trial division, then Pollard's rho with
Brent's cycle detection), `divisors`, `totient`, `crt` (moduli need not
be coprime), `binomial_mod` (Lucas, for a prime modulus) and
`fibonacci` (exact through F(92)). A modulus must be positive: a
function given one <= 0 returns `none`, 0 or `false` rather than
panicking, and no result is negative.

#### `math/big`

Arbitrary-precision integers and exact fractions: cryptography, ids and
amounts past 64 bits, exact combinatorics, checking int arithmetic
against the truth. Written in slang.

```slang
import "math/big";

let a = big.parse("123456789012345678901234567890", 10) ?? big.zero();
a.mul(big.from_int(987654321)).format(10);   // 121932631124828532112482853211126352690
big.from_int(2).pow(127).sub(big.one());     // a Mersenne prime
a.mod_pow(e, m) ?? big.zero();               // none for m <= 0
a.mod_inv(m);                                // opt
big.from_bytes_be(key_bytes);

let r = big.rat_parse("0.125") ?? big.rat_zero();   // 1/8: exact, not a float
r.add(big.rat_parse("1/3") ?? big.rat_zero()).format();   // 11/24
```

- **`Int`:** `add`, `sub`, `mul`, `div`/`rem` (truncating, as `/` and
  `%`), `div_floor`/`modulo` (flooring; `modulo` is never negative),
  `pow`, `mod_pow`, `mod_inv`, `gcd`, `sqrt` (integer), `cmp`, `eq`,
  `sign`; `shl`, `shr` (arithmetic), `and`, `or`, `xor`, `not` and
  `bit` on the two's-complement form, as Go and Python define them;
  `parse(s, base)` (2 to 36, `_` separators, `0x`/`0o`/`0b`),
  `format(base)`, `int_of` (opt), `float_of`, `bytes_be`,
  `from_bytes_be`.
- **`Rat`:** always reduced with a positive denominator. `rat`,
  `rat_parse` ("3/4", "-12.75", "2.5e-3", exact), `add`, `sub`, `mul`,
  `div`, `cmp`, `floor`, `ceil`, `round` (half to even), `float_of`,
  `format`, `format_decimal(places)`.

An `Int` is immutable and can be shared between tasks. Limbs are 32
bits, so every partial product fits a `u64`; multiplication is
schoolbook below 256 limbs (8192 bits, where it measured as fast) and
Karatsuba above, division is Knuth's algorithm D, and `mod_pow` with an
odd modulus uses Montgomery multiplication with a 4-bit window, so no
step divides. A 2048-bit product takes about 4 us and a 2048-bit
modular power with a 1024-bit exponent about 12 ms (Apple M1 Pro); this is a portable
library, not a constant-time one, so keep secret-key cryptography in
`crypto`. `parse` refuses text over 100,000 characters and `pow` a
result over 16 million bits, to bound the work an input can ask for.
The tests check every operation against Python's integers on 300
random pairs up to 5000 bits, and modular powers on 100 moduli.
#### `math/finance`

Time value of money, loans, fees and market data. Analysis takes
floats; anything booked (a schedule, a fee, a split) takes and returns
`decimal.Decimal` and adds up to the cent.

```slang
import "math/finance";
import "decimal";

finance.npv(0.08, [-1000.0, 300.0, 400.0, 500.0]);    // 17.629...
finance.irr([-1000.0, 300.0, 400.0, 500.0]);          // ok(0.08896...)
finance.xirr(flows, days);                            // dated flows, actual/365
finance.pmt(0.05 / 12.0, 360, 250000.0, 0.0, false);  // -1342.05

let p = decimal.parse("250000.00") ?? decimal.zero();
let rate = decimal.parse("0.05") ?? decimal.zero();
let rows = finance.amortize(p, rate, 360, 12);        // [Payment], to the cent
finance.progressive(amount, bounds, rates, 2, decimal.Rounding.HalfEven);
finance.prorate(total, [share_a, share_b]);           // largest remainder
```

- **Value:** `npv`, `irr` (safeguarded Newton on the exact derivative
  inside a scanned bracket), `xnpv`, `xirr`, and the spreadsheet set
  `pmt`, `fv`, `pv`, `nper`, `ipmt`, `ppmt` with their sign convention
  (money paid out is negative) and `at_start` for annuities due;
  `effective_rate`, `nominal_rate`, `compound` (n <= 0: continuous),
  `cagr`.
- **Booked money:** `amortize` (interest rounded half-even each period,
  the level payment rounded to the cent, the last payment absorbing the
  difference so the balance ends at exactly zero; every line adds up),
  `prorate` (by decimal weights, through `decimal.allocate`),
  `apply_bps`, `progressive` (marginal brackets, as income tax),
  `tiered` (the whole amount at its tier's rate).
- **Market data:** `vwap`, `vwap_decimal`, `twap`, `candles` and
  `candle_builder` (OHLCV bars from a trade feed, aligned to the
  interval), `max_drawdown`, `bps_change`.

`irr` and `xirr` are an error, not a guess, when the flows never change
sign or no rate in (-99%, 100000%) balances them; with several sign
changes they return the lowest rate.
#### `math/interp`

Values between known points: fee schedules, tiered rates, pricing and
yield curves, calibration tables.

```slang
import "math/interp";

let fees = interp.linear([0.0, 1000.0, 10000.0], [2.5, 1.8, 0.9]) ?? interp.empty();
fees.at(4200.0);                     // 1.48
let tier = interp.step([0.0, 100.0, 500.0], [10.0, 8.0, 5.0]) ?? interp.empty();
tier.at(250.0);                      // 8: the tier 250 falls in
let curve = interp.monotone(days, rates) ?? interp.empty();   // smooth, no overshoot
curve.at(45.0);
curve.slope(45.0);
curve.set_extrapolate(interp.Extrapolate.Linear);

let gr = interp.grid([1.0, 5.0], [0.0, 100.0, 500.0], prices);  // 2 x 3 values
if let g = gr { g.at(2.5, 140.0); }                           // bilinear
```

- `linear`, `step`, `monotone` (Fritsch-Carlson cubic with
  Fritsch-Butland slopes: smooth, through every point, and never
  overshooting, so monotone data stays monotone) and `spline` (the
  natural cubic spline: the smoothest curve, which can overshoot).
- `at`, `at_all`, `slope`; outside the knots `Extrapolate.Clamp` (the
  default), `Linear` or `None` (NaN).
- `grid(xs, ys, values)`: bilinear interpolation over a rectangular
  table, clamped at its edges.

Constructors check their input (equal lengths, at least one point,
strictly increasing finite xs) and return a `result`. A lookup is a
binary search, but a curve remembers its last segment, so ascending
queries cost O(1) each; that memory makes a curve unsafe to share
between tasks querying at once, so give each its own `copy()` (the knots
are shared, not copied).
#### `math/geo`

Points on the Earth: distances, bearings, "everything within 5 km",
geohash keys for spatial indexes, and geofences.

```slang
import "math/geo";

let berlin = geo.point(52.5200, 13.4050);          // lat, lon in degrees
let paris = geo.point(48.8566, 2.3522);
geo.distance(berlin, paris);                       // 877465 m (haversine)
geo.distance_exact(berlin, paris) ?? 0.0;          // 879699 m (WGS-84)
geo.bearing(berlin, paris);                        // 246.74 degrees
geo.destination(berlin, 90.0, 1000.0);             // 1 km due east
let box = geo.bounding_box(berlin, 5000.0);        // a WHERE clause's lat/lon ranges
geo.geohash(berlin, 7);                            // "u33dc0c"
geo.geohash_neighbors("u33dc0c");                  // the 8 cells around it
geo.contains(fence, p);                            // point in polygon
```

- `distance` is the haversine great-circle distance on a sphere of the
  mean Earth radius (within 0.5% of the ellipsoid); `distance_exact` is
  Vincenty's inverse formula on WGS-84, to well under a millimetre
  (`none` for nearly antipodal points, where it does not converge).
- `bearing`, `destination`, `midpoint`, `distance_to_segment` (how far
  a courier is from the route).
- `bounding_box(center, meters)` and `in_box`: the smallest box holding
  a radius, crossing the antimeridian (`min_lon > max_lon`) or spanning
  every longitude near a pole. Filter an index with the box, then keep
  the rows within `distance`.
- `geohash(p, chars)`, `geohash_decode`, `geohash_box`,
  `geohash_neighbors` (either case accepted).
- `contains` (even-odd rule, for fences small next to a hemisphere) and
  `area` in square metres.
#### `math/optimize`

Solving f(x) = 0, minimising f and integrating it, in one variable:
implied rates, break-even points, the price that maximises revenue, the
area under a curve. Written in slang; every routine stops at a tolerance
or a fixed budget of evaluations and says which in its error, so none
can loop forever whatever f returns (a NaN is an error, not an answer).

```slang
import "math/optimize";

fn f(x: float) -> float { return x * x - 2.0; }
let r = optimize.brent(f, 0.0, 2.0, 1e-12);          // result[Root, str]
(r ?? optimize.no_root()).x;                         // 1.41421356...

// slang has no closures: a function that needs data takes it second
struct Loan { pv: float, pmt: float, n: int }
fn gap(rate: float, l: Loan) -> float { ... }
optimize.brent_with(gap, loan, 0.0001, 0.1, 1e-12);

optimize.brent_min(f, 0.0, 10.0, 1e-9);              // result[Min, str]
optimize.integrate(f, 0.0, math.inf, 1e-10, 1e-10);  // result[Integral, str]
```

- **Roots:** `brent` (Brent's zeroin: superlinear, never slower than
  bisection; the default), `bisect`, `newton` (needs the derivative;
  fast near a simple root, can diverge from a poor start),
  `newton_safe` (Newton kept inside a bracket, bisecting when a step
  would leave it), `bracket` (widens a guess until f changes sign).
- **Minima** of a unimodal f on [a, b]: `brent_min` (parabolic steps with
  golden-section fallbacks, as scipy's `fminbound`), `golden`. x is good
  to about sqrt(machine epsilon) relative, the limit for any minimiser.
- **Integrals:** `integrate` (adaptive 7/15-point Gauss-Kronrod as
  QUADPACK's QAG, with infinite bounds mapped onto finite ones) and
  `simpson` (adaptive, finite bounds). Each returns the value, an error
  estimate and the number of evaluations.

Each routine has a `_with` form whose f takes a context value of any type
as its second argument, for the data a closure would carry.
#### `math/shard`

Map a key to one of n nodes so each node gets an even share and a change
in the node set moves as few keys as possible: sharding databases and
caches, partitioning queues, sticky load balancing.

```slang
import "math/shard";

shard.jump_str(user_id, 16);                 // bucket in [0, 16)

let r = shard.rendezvous(["db-a", "db-b", "db-c"]);
r.node(r.pick_str(user_id) ?? 0);            // the node's name
r.pick_n_str(user_id, 2);                    // primary and a replica

let ring = shard.ring(160);                  // 160 points per unit of weight
ring.add("cache-1", 1);
ring.add("cache-2", 2);                      // twice the keys
ring.get_str(key) ?? "";

let m = shard.maglev(["lb-1", "lb-2", "lb-3"], 65537);
m.pick_str(flow_id);                         // O(1): one table read
```

| Scheme | Lookup | Memory | Remove any node | Weights | Use for |
|---|---|---|---|---|---|
| `jump` (Lamping and Veach) | O(log n) | none | only the last | no | a growing count of shards |
| `rendezvous` (HRW) | O(nodes) | names | yes, only its keys move | yes | up to a few hundred nodes, replicas |
| `ring` (Karger) | O(log points) | 16 B per point | yes | yes | many nodes |
| `maglev` (Google) | O(1) | 4 B per entry | rebuild; little extra movement | no | load balancers |

Every scheme hashes with a fixed function (`shard.hash_str`,
`hash_int`), so every process and host maps a key to the same node.
Rendezvous weights follow Schindelhauer and Schomaker (`-w / ln(u)`), so
a node gets keys in proportion to its weight; a ring's markers depend
only on the node's name, so they are the same after every rebuild.
#### `math/sketch`

Fixed-memory, mergeable estimates for live servers: how many distinct
users, how often each key, which keys are heaviest, have we seen this
before, and latency percentiles, without keeping the items. Written in
slang; every sketch of a kind merges with another built with the same
parameters, so tasks and hosts each keep their own and combine.

```slang
import "math/sketch";

let users = sketch.hyperloglog(14);          // 16 KB, 0.81% error
users.add_str(user_id);
users.count();

let hits = sketch.count_min(0.001, 0.01);    // within 0.1% of the total, 99% of the time
hits.add_str(ip, 1);
hits.estimate_str(ip);

let heavy = sketch.top_k(100);               // Space-Saving
heavy.add(path);
heavy.top();                                 // [Item { key, count, error }]

let seen = sketch.bloom(1000000, 0.01);      // 1.2 MB
seen.add_str(key);
seen.contains_str(key);                      // false: certainly not added

let live = sketch.cuckoo(100000);            // like a Bloom filter, with remove
live.add_str(id); live.remove_str(id);

let lat = sketch.histogram(60000000, 7);     // 1 us .. 60 s, 0.8% precision
lat.record(elapsed_us);
lat.quantile(0.99);
lat.buckets(sketch.exponential_bounds(1000, 2.0, 12));   // Prometheus le= counts

let keep: [Event] = [];                      // a uniform sample of 100
let rs = sketch.reservoir(100, rand.new(7));
if let slot = rs.offer() {
    if slot == len(keep) { push(keep, e); } else { keep[slot] = e; }
}
```

- **`HyperLogLog`** (Flajolet et al. with Ertl's 2017 estimator, no bias
  tables): `add_str`/`add_int`/`add_bytes`/`add_hash`, `count`,
  `estimate`, `merge`, `encode`/`decode_hyperloglog`. Precision 4 to 18;
  the error is 1.04/sqrt(2^p).
- **`CountMin`** (Cormode and Muthukrishnan): never under the true count,
  at most epsilon * total over it with probability 1 - delta;
  `set_conservative(true)` tightens skewed data. `count_min_sized(w, d)`,
  `total`, `merge`, `clear`, `encode`/`decode_count_min`.
- **`TopK`** (Space-Saving, Metwally et al.): every key above total/k is
  kept; each count carries its maximum error. O(log k) per add; `merge`
  follows Agarwal et al.
- **`Bloom`**: the split-block layout Parquet and Impala use, one 32-byte
  block per key, so an add or a lookup touches one cache line. `fill`,
  `fpp` (the false-positive rate it has now), `merge`, `encode`.
- **`Cuckoo`** (Fan et al.): 16-bit fingerprints in buckets of four,
  0.012% false positives at 95% load, with `remove`. A fingerprint that
  finds no room is kept aside, so a full filter refuses new keys rather
  than losing an old one.
- **`Histogram`**: HdrHistogram's log-linear buckets: exact below
  2^precision, then 2^(precision-1) buckets per power of two. Exact
  `count`, `sum`, `mean`, `min`, `max`; `quantile`, `rank_of`, `buckets`,
  `merge`; `exponential_bounds` and `linear_bounds` for Prometheus.
- **`Reservoir`** (Algorithm L, Li 1994): the sample is your own list of
  any type; most items cost a counter increment and no random draw.

Keys hash with `hash_str` (over `strings.hash`), `hash_int` or
`hash_bytes`, or pass your own 64-bit hash to the `*_hash` methods. The
hashes are fixed across releases on little-endian CPUs, so `encode`d
sketches merge across hosts. None of the sketches locks: one per task,
then `merge`.
#### `math/vec`

Bulk arithmetic on `[float]` and `[f32]` vectors, for embedding search,
recommendations and scoring. Native: each kernel runs eight to
thirty-two accumulators over raw memory, with 256-bit fused
multiply-adds on x86-64 CPUs that have AVX2 and FMA (chosen at run
time), which a slang loop cannot do.

```slang
import "math/vec";

let a = [0.1, 0.7, 0.2];
let b = [0.3, 0.5, 0.2];
vec.dot(a, b);                       // 0.42
vec.cosine(a, b);                    // in [-1, 1]
vec.distance(a, b);                  // Euclidean
vec.normalize(a);                    // in place; returns the old norm

// search: rows is n vectors of `dim` numbers, one after another
let best = vec.top_k_cosine(query, rows, 384, 10);   // [int], best first

let small = vec.to_f32(a);           // half the memory
let q8 = vec.quantize(small);        // bytes: a quarter of an [f32]
vec.dot_q(q8, vec.quantize(vec.to_f32(b)));
```

- **Reductions:** `dot`, `sum`, `norm`, `distance`, `distance2`
  (squared), `cosine` (NaN for a zero vector), `argmax`, `argmin`
  (NaN skipped; -1 for an empty list).
- **In place:** `scale(a, s)`, `axpy(alpha, x, y)` (`y += alpha * x`),
  `add(y, x)`, `sub(y, x)`, `mul(y, x)` (elementwise), `normalize(a)`.
- **Search:** `top_k(a, k)` (indexes of the k largest, best first, ties
  to the lower index), `scores(query, rows, dim)` (every row's dot
  product), `top_k_dot` and `top_k_cosine(query, rows, dim, k)`: a
  k-entry heap, no copy of the scores, one pass over each row.
- **Storage:** `to_f32`, `to_f64`, `quantize` (symmetric int8: a
  4-byte scale, then a byte per element), `dequantize`, `dot_q` (an
  exact integer sum, times both scales).

The vectors of one call must have the same element type (a compile
error otherwise, naming `to_f32`/`to_f64`) and the same length (a
panic naming the call otherwise). Nothing allocates except the
functions that return a new list or bytes. On a 1536-float dot product
`vec.dot` takes 230 ns for `[f32]` and 307 ns for `[float]` on an Apple
M1 Pro (NEON), against 1410 ns for the same loop written in slang; x86-64
with AVX2 is faster. Sums are taken in a
different order from a left-to-right loop, and on x86-64 in a different
order with and without AVX2, so results can differ in their last bits
between machines.

#### `decimal`

Exact decimal arithmetic for money: up to 38 significant digits (SQL's
`DECIMAL(38)`), an explicit scale, seven rounding modes, and overflow as
`none` or an error, never a wrap.

```slang
import "decimal";

guard let price = decimal.parse("19.99") else |e| { panic(e); }   // result[Decimal, str]
let total = decimal.mul(price, decimal.from_int(3)) ?? decimal.zero();   // 59.97
let rate = decimal.parse("0.075") ?? decimal.zero();
let vat = decimal.mul_round(total, rate, 2, decimal.Rounding.HalfEven)
          ?? decimal.zero();                    // 4.50
decimal.format(vat);                            // "4.50"
decimal.div(total, decimal.from_int(7), 2, decimal.Rounding.HalfEven);  // ok(8.57)
decimal.split(total, 2);                        // [29.99, 29.98]: no cent lost
decimal.allocate(total, [1, 2]);                // ok([19.99, 39.98])
decimal.to_units(total, 2, decimal.Rounding.HalfEven) ?? 0;   // 5997
decimal.eq(decimal.parse("1.5") ?? total, decimal.parse("1.50") ?? total);  // true
```

A `Decimal` is a coefficient and a scale (digits after the point, 0 to
38), kept as Postgres's `numeric` keeps it: `"1.50"` stays 1.50, `add`
keeps the larger scale, `mul` adds the two. It is a value (five base-10^9
limbs), so arithmetic allocates nothing; only `format`, `split` and
`allocate` build something on the heap.

- **Exact unless you ask.** `add`, `sub` and `mul` are exact and return
  `none` when the result needs more than 38 digits (or `mul`, a scale past
  38: use `mul_round`). `mul_round`, `div` and `round` round to the scale
  you give, by the `Rounding` you give: `HalfEven` (banker's, the usual
  choice for money), `HalfUp`, `HalfDown`, `Down` and `Up` (toward and
  away from zero), `Floor`, `Ceiling`. `div` is an error for a zero
  divisor.
- **Parsing is strict**, like `to_int`: an optional sign, digits, an
  optional fraction and exponent (`"1.5e3"`). No spaces, separators,
  leading or trailing point, NaN or infinity. `parse_bytes(b, lo, hi)`
  reads a number inside a buffer without making a str. `from_float`
  goes through the float's shortest text, so `0.1` is 0.1, not
  0.1000000000000000055511151231257827.
- **Comparing:** `cmp`, `eq`, `lt`, `le`, `gt`, `ge`, `min`, `max` compare
  values, so 1.5 equals 1.50. Structs have no `==`. Use `normalize` (strip
  trailing zeros) before a Decimal becomes a map key.
- **Splitting money:** `split(d, n)` and `allocate(d, weights)` divide an
  amount at its own scale so the parts add up to it exactly. The
  leftover smallest units go to the parts with the largest remainders,
  earlier ones first.
- **JSON and Postgres.** A `decimal.Decimal` field is written by
  `json.encode` as a string holding its exact text (`"19.90"`), which is
  safe for JavaScript clients, whose numbers lose digits past 2^53.
  `json.decode` reads one from a string or a number, exactly, without a
  float in between. `pg.arg_decimal(d)` binds one for a `numeric`
  parameter, and `pg.get_decimal(rows, r, c)` reads a `numeric` or
  integer column at the scale Postgres reports. NaN and infinity are
  errors.

#### `rand`

Seeded, non-cryptographic random numbers for tests, simulations, sampling
and retry jitter. One seed fixes the whole sequence on every platform, so
a test that draws random inputs fails the same way on CI and on a laptop.

```slang
import "rand";

let r = rand.new(42);                  // same seed, same sequence
rand.below(r, 10);                     // int in [0, 10)
rand.between(r, 1, 6);                 // int in [1, 6], ends included
rand.unit(r);                          // float in [0, 1)
rand.chance(r, 0.25);                  // true about one time in four
rand.shuffle(r, xs);                   // reorders xs in place
rand.pick(r, xs) ?? fallback;          // none when xs is empty

// retry number `attempt` (0 first): uniform in [0, min(cap, base * 2^attempt)]
time.sleep(rand.backoff(r, attempt, 100000000, 30000000000));
rand.jitter(r, 60000000000, 0.1);      // 60s, give or take 10%
rand.normal(r);                        // mean 0, stddev 1
rand.exponential(r) / rate;            // waiting times
```

The generator is `xoshiro256**`, seeded through `splitmix64`. The tests pin
its exact outputs against the authors' C code, so a seed means the same
sequence in every slang release. Draws are unbiased: `below` and `between`
redraw rather than take a plain modulo, and `between` covers the full
`int` range. `below(r, 0)` and `between(r, 5, 1)` panic, like an index out
of range, since there is no value to return. `backoff` uses full jitter,
which spreads clients that failed together across the whole interval, and
saturates at `cap` rather than overflowing. An `Rng` is not locked: give
each spawned task its own with `rand.fork(r)`, which stays reproducible
from the parent's seed. `rand.from_os()` seeds from the OS
(`/dev/urandom`) when runs should differ; importing `rand` links no
OpenSSL. Neither is for secrets: tokens, keys and salts come from
`crypto.rand`, because this generator's outputs reveal its state.

`normal` and `exponential` use the ziggurat method (Marsaglia and Tsang,
256 layers, the tables `rand_distr` uses): about 99% of draws are one
64-bit step, a table lookup and a multiply, with no logarithm or
trigonometry. Tails beyond the base layer use Marsaglia's exact tail
method. `math/stats` distributions sample through these.

#### `sort`

Sorting lists in place with Go's `sort` engine shape, plus binary
search over what is already sorted. `ints`, `floats` and `strings`
sort by native comparison; `by` sorts any list of anything by a key
function returning `int`, `float` or `str`; `by_stable` keeps equal
keys in their original order; the `search` functions binary-search a
sorted list and answer `opt[int]`.

```slang
import "sort";

let xs = [5, 3, 9, 1, 3];
sort.ints(xs);                       // in place, ascending
let i = sort.search_ints(xs, 3) ?? -1;

let users = load_users();
sort.by(users, user_age);            // key fn -> int, float or str
sort.by_stable(users, user_name);    // equal keys keep original order

let names: [str] = [];
for u in users { push(names, u.name); }
sort.strings(names);

let fs = [3.5, 1.0, 0.0 / 0.0, 0.5];
sort.floats(fs);                     // NaN values sort first (Go's rule)
```

The unstable sorts allocate nothing; each runs an entry pass that
answers already-sorted and fully-reversed lists in one scan, and the
quicksort settles each duplicate group in one partition pass, so
four-valued million-element lists sort in tens of milliseconds.
`by_stable` merges with one scratch list of about n/2 elements.

#### `uuid`

UUIDs per RFC 9562: make version 4 (random) and version 7 (time-ordered),
check, parse and convert. An id is a plain `str` in canonical form (36
characters, lowercase hex, hyphens at 8, 13, 18 and 23), the form JSON,
logs and Postgres's `uuid` text already use, so it crosses those
boundaries unconverted and has exactly one spelling to compare or key a
map by.

```slang
import "uuid";

guard let id = uuid.v7() else |e| {
    panic(e);                          // only if the OS has no randomness
}
uuid.is_valid(id);                     // true: canonical form only
uuid.version(id) ?? 0;                 // 7
uuid.time_ms(id) ?? 0;                 // unix ms it was made

let p = uuid.parse("{0190F4E2-7C1A-7B3E-9F21-6C0D5A4E8B17}");
// ok("0190f4e2-7c1a-7b3e-9f21-6c0d5a4e8b17"); also urn:uuid: and 32 hex
let bad = uuid.parse("0190f4e2-7c1a");
// err("uuid: want 36 characters (8-4-4-4-12 hex digits), got 13")
```

Use `v7` for anything stored, primary keys above all: its first 48 bits
are the creation time in milliseconds, so ids sort by time and new rows
append to an index instead of landing on random pages. Within one
millisecond the order is random, because `v7` keeps no state and any task
may call it without a lock. `v4` is 122 random bits and reveals nothing,
not even when it was made. Both draw from `crypto.rand`, and return an
error rather than an id from a weaker source. `v7_at(unix_ms)` stamps a
given time (tests, ids that carry an event's time); `to_binary` and
`from_binary` convert to and from the 16-byte form; `uuid.NIL` and
`uuid.MAX` are the RFC's two special values. `is_valid` accepts any
version and variant, so ids from Postgres's `gen_random_uuid()` or other
services pass.

#### `csv`

CSV (RFC 4180): read a whole document or stream a large one, and write.

```slang
import "csv";

guard let rows = csv.parse("name,qty\n\"Smith, J\",3\n") else |e| { panic(e); }   // result[[[str]], str]
csv.to_maps(rows);                                     // the header row as keys: [map[str]str]

let o = csv.options();
o.sep = 9;                                             // TSV
o.comment = 35;                                        // skip lines starting with #
csv.parse_with(text, o);

// streaming: feed what you read, take the records that are whole
let rd = csv.new_reader(csv.options());
csv.feed(rd, chunk);                                   // as often as needed
let nr = csv.next(rd);                                 // result[opt[[str]], str]; none: feed more
csv.end(rd);                                           // then next() returns what remains

csv.format(rows);                                      // CRLF, quoted only where needed
let w = csv.write_options();
w.spreadsheet_safe = true;                             // '=1+1 stays text in a spreadsheet
csv.format_with(rows, w);
```

Quoted fields may hold separators, doubled quotes and line breaks.
Line endings are CRLF or LF, and empty lines are skipped. Errors name
the line: `csv: line 12: text after a closing quote`.

**Strictness.** A quote inside an unquoted field, or text after a closing
quote, is refused unless `lazy_quotes` is set, which reads them as data,
as Go's `LazyQuotes` does. By default every record must be as wide as
the first; set `fields_per_record` to a fixed width, or -1 to allow any.

**Limits.** The input decides how big things get, so `max_field` (1 MiB),
`max_record` (16 MiB) and `max_fields` (4096) bound it. A record still
incomplete past `max_record` is refused without buffering more.

**Streaming** keeps one record's worth of input. Fed chunks are joined
only when a record needs them, and a record far larger than one chunk is
rescanned O(log n) times, not once per chunk. There are no callbacks:
slang has no closures, so the caller does the reading and the reader
only parses.

**Writing.** A field is quoted when it holds the separator, the quote or
a line break, or begins with a space or tab. A record of one empty field
is written as `""`, so it does not read back as an empty line.
`spreadsheet_safe` prefixes fields beginning with `=`, `+`, `-`, `@`,
tab or CR with `'`. That keeps a spreadsheet from running them as
formulas (CSV injection), but it changes the data, so use it only for
files meant for spreadsheets.

**Cost.** The byte scan is native (`encoding.csv_record`); the package
assembles fields. On a 7.2 MB, 120,000-row file, streaming took about
69 ms against about 17 ms for Go's `encoding/csv` record loop (Apple M1
Pro); the rest is one string per field. `parse` holds every field at
once and took about 58 ms; stream big files anyway, so memory stays flat.

#### `toml`

TOML v1.0.0: decode a config file into your own types, or convert it to
JSON.

```slang
import "toml";

struct Db { host: str, port: int, replicas: [str], timeout_ms: opt[int] }
struct Config { name: str, db: Db }

let r: result[Config, str] = toml.decode(text);
guard let cfg = r else |e| { panic(e); }   // "toml: line 4: ..."

toml.to_json(text);                                      // result[str, str]
```

`decode` is `to_json` then `json.decode`, so a document decodes into
whatever JSON does: structs, `gc struct`s, lists, maps, `opt` (a missing
key is `none`) and enums, and an offset date-time into a `timez.Time`.
Tables keep their keys in document order.

**Values in JSON.** Strings, integers and booleans are the same JSON
values. Floats are numbers, except `inf` and `nan`, which have no JSON
form and become `null`, as `json.encode` writes them. An offset
date-time is an RFC 3339 string with `T` and `Z` (`1979-05-27T07:32:00Z`,
`...-07:00`); local date-times, dates and times are strings as written.
A string may hold U+0000 (as `\u0000`), though a slang `str` cannot.

**Strictness.** All of TOML 1.0, and everything it forbids is an error
naming the line: a key or table defined twice, a table extended after it
was closed, an integer outside 64 bits, an invalid date, a control
character in a string, a bare CR, invalid UTF-8. Nesting is limited to
256 levels. A subnormal float (below about 2.2e-308) is refused, as
`to_float` refuses one. tests/toml_parity checks 748 documents against
Python's `tomllib`: the spec's examples, one invalid document per rule,
and seeded random and mutated ones.

**Cost.** One pass over the bytes builds a tree that holds each value's
JSON text, so nothing is decoded twice. A string with nothing to escape
and a plain decimal integer are a single copy of their source. On a 1.1
MB document of 6,000 tables, `to_json` took about 33 ms against about
48 ms for Go's BurntSushi/toml decoding into `map[string]any` and about
140 ms for Python's `tomllib` (Apple M1 Pro, `bench/pkg/toml`). A config file of a few KB parses in microseconds.

#### `yaml`

YAML 1.2 for configuration files: decode into your own types, or convert
to JSON.

```slang
import "yaml";

struct Db { host: str, port: int, replicas: [str], timeout_ms: opt[int] }
struct Config { name: str, db: Db }

let r: result[Config, str] = yaml.decode(text);
guard let cfg = r else |e| { panic(e); }   // "yaml: line 4: ..."

yaml.to_json(text);              // result[str, str]: the stream's one document
yaml.to_json_all(text);          // result[[str], str]: every document (--- between them)
let all: result[[Config], str] = yaml.decode_all(text);
```

`decode` is `to_json` then `json.decode`, so a document decodes into
whatever JSON does: structs, `gc struct`s, lists, maps, `opt` (a missing
key is `none`) and enums. Mappings keep their keys in document order.
`to_json` and `decode` take a stream of exactly one document (none reads
as `null`); `to_json_all` and `decode_all` take any number.

**What is read.** Block and flow mappings and sequences; plain, single-
and double-quoted scalars; literal (`|`) and folded (`>`) block scalars
with chomping (`-`, `+`) and indentation indicators; comments; several
documents (`---`, `...`); anchors (`&a`) and aliases (`*a`); merge keys
(`<<: *base`); and the core tags (`!!str`, `!!int`, `!!float`, `!!bool`,
`!!null`, `!!map`, `!!seq`).

**What is refused**, as an error naming the line: other tags (`!custom`,
`%TAG`), explicit keys (`? key`), a mapping or sequence used as a key, a
recursive alias, a duplicate key, and tabs in indentation.

**Plain scalars** resolve by YAML 1.2's core schema, so `yes`, `no`, `on`
and `off` are strings, not booleans as in YAML 1.1. `null`, `~` and an
empty value are null; `true`/`false` (and `True`, `TRUE`, ...) are
booleans; `12`, `-3`, `0o17` and `0x1F` are integers, which must fit 64
bits; `1.5`, `.5`, `1e3`, `.inf` and `.nan` are floats, the last two
`null` in JSON, as `json.encode` writes them. Anything else, dates
included, is a string. A key's JSON name is its text, so `1:` and `"1":`
are the same key.

**Aliases** share the node they name; writing the JSON expands them.
Expanding to more than four times the document's own nodes (at least a
million) is an error, so a few lines of nested aliases ("billion laughs")
cannot blow up. Anchors belong to their document. Nesting is limited to
256 levels.

**Checked** against ruamel.yaml (YAML 1.2) on 732 streams in
tests/yaml_parity: config files and edge cases, invalid streams for each
rule, and seeded random and mutated ones. Where ruamel departs from YAML
1.2 (`1_000` and `0b101` as numbers, timestamps, tabs after `key:`), this
package follows the spec.

**Cost.** One pass builds a tree of each value's JSON text; a one-line
plain scalar, a quoted string without escapes and a plain integer are a
single copy of their source. On a 1.1 MB document of 5,000 entries,
`to_json` took about 46 ms against about 60 ms for Go's `gopkg.in/yaml.v3`
decoding into `any` (Apple M1 Pro, `bench/pkg/yaml`). A
config file of a few KB parses in well under a millisecond.

#### `xml`

XML 1.0 with namespaces, for the APIs that still speak it: SOAP, payment
gateways, SAML, RSS and Atom, sitemaps. Parse into a tree, read it, write
one back.

```slang
import "xml";

guard let doc = xml.parse(body) else |e| { panic(e); }   // "xml: line 3 col 9: ..."
let title = doc.find("channel/title") ?? doc;              // a path of local names
for item in doc.find_all("channel/item") {
    println(item.child_text("link"));
}
let env = xml.parse(soap) ?? doc;
let body_el = env.child_ns("http://schemas.xmlsoap.org/soap/envelope/", "Body");

let out = xml.element("note").set_attr("id", "7").add(xml.element("to").add_text("Ada & Bob"));
xml.write(out);                          // ok("<note id=\"7\"><to>Ada &amp; Bob</to></note>")
```

A `Node` is an `Element`, `Text`, `Comment` or `Pi` (`n.kind`), with
`name` as written, `local`, `ns` (the namespace URI), `attrs`, `children`
and `text`. `attr(name)`, `attr_ns(ns, local)`, `child(local)`,
`child_ns`, `children_named`, `elements()`, `text_content()` and
`child_text(local)` read it. Adjacent text, CDATA and references are one
`Text` node. Comments and PIs are dropped unless `Limits.keep_comments`.

**What it refuses.** A DOCTYPE, by default: DTDs are how entity expansion
("billion laughs") and external entities (XXE) get in.
`Limits.skip_doctype` skips one without an internal subset (old RSS feeds
carry one), and an internal subset is always refused. Entities other than
the five predefined ones and character references are refused, and so is
anything not well-formed: mismatched tags, duplicate attributes, an
unbound prefix, `<` in an attribute, `]]>` in text, `--` in a comment, a
control character, content after the root. Encodings other than UTF-8
(and US-ASCII) are refused. Limits: 16 MiB, 256 levels, 1024 attributes
on an element, a million nodes. Every error names the line and column.
`tests/xml_parity` checks 64 documents against Python's expat: the same
verdicts, and the same tree for the accepted ones (one deliberate
difference: an `ISO-8859-1` declaration).

**Writing** escapes text and attribute values. A name that is not an XML
name, a comment holding `--`, or a control character is an `err`, never
a broken document. Declare namespaces as attributes (`xmlns:p`).

**Cost.** On a 3.7 MB RSS feed of 20,000 items, `parse` took about 73 ms,
against about 101 ms for Go's `encoding/xml` into a generic tree and 61 ms
for Python's ElementTree (C expat), on an Apple M1 Pro (`bench/pkg/xml`).
Parse documents of that size off the request path.

#### `cache`

An in-process cache: string keys, any value type, bounded by entry count
(and optionally by bytes), least recently used out first, with an
optional time to live, and a loader that runs once per key however many
tasks ask at the same moment.

```slang
import "cache";

let o = cache.options();
o.max_entries = 50000;
o.ttl_ms = 30000;                                          // 0: never expires
let cr: result[cache.Cache[User], str] = cache.new(o);
guard let users = cr else |e| { panic(e); }

cache.put(users, "u:42", u);
cache.get(users, "u:42");                                  // opt[User]
cache.put_ttl(users, "u:7", u7, 1000);                     // its own time to live
cache.put_sized(users, "u:9", u9, 512);                    // counts towards max_bytes
cache.remove(users, "u:42");
cache.stats(users);                                        // hits, misses, evictions, ...

let r = cache.get_or_load(users, "u:42", db, load_user);   // result[User, str]
fn load_user(db: pg.Pool, key: str) -> result[User, str] { ... }
```

**Shards.** The cache is split into shards (16 by default), each with its
own lock, hash table and recency list, so tasks on different workers
rarely wait for each other. A key is hashed once with `strings.hash`; the
low bits pick its shard. Limits are per shard (`max_entries / shards`), so
the entry evicted is the least recently used of its shard, and a cache
filled to its limit holds slightly fewer than `max_entries` when its keys
spread unevenly (998,222 of 1,000,000 in the benchmark), as in most
sharded caches.

**The table** is the shard's own open-addressing table, not a `map`:
`map`'s `del` keeps insertion order and so takes time linear in the map's
size, and a cache deletes on every eviction. The table deletes by
backward shift in constant time on average, grows at half full, and
reuses the hash that chose the shard.

**Expiry** is checked when an entry is read: an expired entry is dropped
and counted. Entries nobody reads leave as the shard's least recently used.

**Loading once.** On a miss, `get_or_load` runs the loader in its own
task; callers that ask for the same key meanwhile wait for its result. A
loader's error, or its panic's message, goes to every waiter and nothing
is cached. slang has no closures, so what the loader needs comes in as
`ctx`.

**Cost.** Linux container, 4 workers on 4 CPUs, 100,000 keys drawn
skewed, a 10,000-entry cache, 90% reads, medians of 4 rounds against Go's
`hashicorp/golang-lru/v2` (one lock) and `ristretto`:

| | slang `cache` | golang-lru | ristretto |
|---|---|---|---|
| one task, ns/op | 714 | 212 | 268 |
| 8 tasks, ns/op | 320 | 232 | 126 |
| hit rate | 21.0% | 21.0% | 3.1% |
| 1M entries, RSS | 256 MB | 198 MB | -- |

slang's hit rate matches golang-lru's (both are LRU); ristretto admits
few new keys under this skew. Most of slang's single-task gap is below
the cache: a plain `map[str]int` lookup costs 290-400 ns on the same
keys, as `str` is NUL-terminated (length, hashing and `==` walk it).
`bench/cache/run.sh` reproduces this.

#### `x509`

X.509 certificates: read them, check them, and make requests for them.

```slang
import "x509";

guard let certs = x509.parse_pem(pem) else |e| { panic(e); }   // result[[x509.Cert], str]: every CERTIFICATE block
let c = certs[0];
c.common_name; c.dns_names; c.ip_addrs;   // the subject and its subjectAltName entries
c.not_after;                              // unix seconds
x509.expires_in(c);                       // seconds left; negative once expired
x509.matches_host(c, "www.example.com");  // RFC 6125, SANs only

let v = x509.Verify { roots_pem: "", host: "api.example.com", at: 0, purpose: "server" };
x509.verify(certs, v);                    // ok(true), or why not

let key = crypto.ecdsa_p256_private_to_pem(crypto.ecdsa_p256_generate() ?? b"") ?? "";
let names = x509.Request { common_name: "api.example.com",
                           dns_names: ["api.example.com"], ip_addrs: [] };
x509.csr(key, names);                     // result[str, str]: PKCS#10, PEM
x509.self_signed(key, names, 90);         // result[str, str]: a certificate, PEM
```

**`Cert`** holds `der` (exactly the bytes parsed), `subject` and `issuer`
(RFC 4514, most specific first), `common_name`, `serial` (lowercase
hex), `not_before` and `not_after` (unix seconds), `dns_names`,
`ip_addrs`, `emails` and `uris`, `is_ca` and `max_path_len` (-1 when
unset), `key_usage` (`digital_signature`, `key_encipherment`,
`cert_sign`, ...), `ext_key_usage` (`server_auth`, `client_auth`, ...;
others as dotted OIDs), `key_type` (`rsa`, `ec-p256`, `ec-p384`,
`ed25519`, ...) and `key_bits`, `public_key_pem` (SPKI, which crypto's
`*_from_pem` functions take), `signature_alg` and `fingerprint` (SHA-256
of `der`, lowercase hex). `parse_der` takes one certificate or several
concatenated, as a TLS chain arrives.

**Names.** `matches_host` and `verify`'s `host` follow RFC 6125: only
subjectAltName entries count, never the subject CN (browsers and Go
stopped trusting it); a wildcard is only the whole left-most label and
stands for exactly one label; an IP literal matches IP entries, compared
as addresses.

**Verifying.** `chain[0]` is the leaf, the rest intermediates in any
order. `roots_pem` is the trust anchors (`""` for the system's, loaded
once and shared); `at` checks validity at a given time (`0` for now);
`purpose` is `"server"`, `"client"` or `""`. A failure says why, in
words that do not change with the OpenSSL version: `certificate has
expired`, `certificate is not yet valid`, `hostname mismatch`, `IP
address mismatch`, `certificate is not for this purpose`, `certificate
signed by unknown authority`, `self-signed certificate not in the
roots`, `certificate signature does not verify`, `issuer is not a CA`,
`path length constraint exceeded`.

**Client identity (mTLS).** With `net.tls_ctx_require_client` the
handshake has verified the client's chain; read it with
`x509.parse_der(c.peer_certs())` on a link, or
`x509.parse_der(net.tls_peer_certs(ssl))` on a handle from
`net.tls_accept`. `x509` does not import `net`, so a program that only
reads certificates does not link TLS.

**Making them.** `csr` builds the PKCS#10 request an ACME server or any
CA takes: the names, the public key, signed by the private key (RSA, EC
or Ed25519 in PEM). `self_signed` makes a leaf for development TLS and
tests: CA:FALSE, server and client auth, a random 128-bit serial, valid
from now for 1 to 36500 days; verify it by passing its own PEM as the
roots. `Request` needs a common name or at least one DNS name or IP.

All the ASN.1 is OpenSSL's; the package parses no DER itself. Errors
start with `x509: `.

#### `zip` and `tar`

Archives in memory: read every entry of a zip (stored or deflated, ZIP64,
UTF-8 names) or a tar (ustar, pax, GNU long names; a `.tar.gz` is
`compress.gunzip` first), and write either.

```slang
import "tar";
import "zip";

guard let arc = zip.open(data) else |e| { panic(e); }
for e in arc.entries {
    let pr = zip.safe_path(e.name);          // refuses ../, /abs, C:\ (zip slip)
    guard let rel = pr else { continue; }
    if !e.is_dir {
        let body = zip.read(arc, e);         // inflated, size and CRC-32 checked
    }
}

let w = zip.new_writer();
w.add("report.csv", csv_bytes, now_unix);    // deflated, or stored if that is smaller
w.add_stored("logo.png", png, now_unix);
let out = w.finish();                        // result[bytes, str]

let tr = tar.parse(tar_bytes);               // result[[tar.Entry], str]
let tw = tar.new_writer();
tw.add_file("bin/run.sh", script, 493, now_unix);    // mode 0755
tw.add_symlink("current", "releases/42", now_unix);
let tb = tw.finish();
```

**Reading is checked against the archive itself.** A zip is read from its
central directory, as unzip does. Each entry's local header must be where
the directory says, its data inside the archive, and no two entries may
share bytes: overlapping entries are how a 40 KB zip claims petabytes.
An entry inflates to at most the size the directory states, and must
match it and its CRC-32. `zip.Limits` bounds one entry (256 MiB), all of
them together (1 GiB) and their count. Every tar header's checksum is
checked, and a size may be octal or GNU base-256. A pax header's `path`,
`linkpath`, `size`, `mtime`, `uid` and `gid` override the ustar fields.
Data past the end of the archive is an error, never a short entry.
Encrypted zip entries and methods other than stored and deflate are
listed but not read. Zip names must be UTF-8, so CP437 names are refused.

**Names are never trusted.** Neither package touches the file system.
`safe_path` gives back a relative, cleaned name, or an error for an
absolute path, a `..` segment, a drive letter, a backslash or a NUL.
Check a tar symlink's target the same way before creating it. Writers
refuse such names, and the same name twice.

**Times** are Unix seconds. A zip's MS-DOS timestamp has no zone and
2-second steps; it is read as UTC, and the extended timestamp extra field
wins when present. `tests/archive_interop` reads archives made by
Python's `zipfile` and `tarfile`, Info-ZIP and bsdtar. What these writers
write was checked with `unzip -t`, Python and bsdtar.

#### `byteutil`

Search, trim, and split on the `bytes` type — no new syntax. The
package cannot be named `bytes` because that token is the type.

```slang
import "byteutil";

byteutil.find(b"hello", 0, 108);     // 2, or -1
byteutil.has_prefix(b"hello", b"he");
byteutil.has_suffix(b"hello", b"lo");
byteutil.trim(b"  hi\r\n");          // b"hi" (space/tab/CR/LF)
byteutil.split(b"a,b", 44);          // [b"a", b"b"]
```

#### `flags`

Command-line options, parsed out of `proc.args()`. A slang-source stdlib
package. Declare the flags on a `Set`, parse, read the values back:

```slang
import "flags";
import "proc";

let fs = flags.new("greet", "print a greeting");
fs.add_str("name", "n", "world", "who to greet");
fs.add_int("count", "c", 1, "how many times");
fs.add_bool("loud", "l", false, "shout");
fs.add_list("tag", "t", "label to attach (repeatable)");

let p = fs.parse_or_exit(proc.args());

let greeting = "hello " + p.get_str("name");
if p.get_bool("loud") { greeting = greeting + "!"; }
let i = 0;
while i < p.get_int("count") { println(greeting); i = i + 1; }
for file in p.args() { println("file: " + file); }
```

```
$ greet -n bob -c 2 -l a.txt b.txt
hello bob!
hello bob!
file: a.txt
file: b.txt
$ greet --help
Usage: greet [options] [args...]

print a greeting

Options:
  -n, --name <str>   who to greet (default: "world")
  -c, --count <int>  how many times (default: 1)
  -l, --loud         shout
  -t, --tag <str>    label to attach (repeatable)
  -h, --help         show this help
```

| Declare | Value type |
|---|---|
| `fs.add_str(name, short, default, usage)` | `str` |
| `fs.add_int(name, short, default, usage)` | `int` |
| `fs.add_float(name, short, default, usage)` | `float` |
| `fs.add_bool(name, short, default, usage)` | `bool` |
| `fs.add_list(name, short, usage)` | `[str]`, one entry per occurrence |
| `fs.require(name)` | the flag must appear |
| `fs.set_takes("<file>...")` | positional synopsis on the usage line (`""` for none) |
| `fs.stop_at_first_arg()` | flags end at the first positional (subcommands) |

| Read | |
|---|---|
| `p.get_str(name)` / `get_int` / `get_float` / `get_bool` / `get_list` | the value, or the default |
| `p.is_set(name)` | did the command line set it? |
| `p.args()` | positional arguments, in order |
| `p.wants_help()` | was `-h` / `--help` given? |
| `fs.parse(args)` | `result[Parsed, str]` |
| `fs.parse_or_exit(args)` | `Parsed`; on a usage error prints to stderr and exits 2, on `--help` prints the usage and exits 0 |
| `fs.usage()` | the help text as a `str` |

What a command line may contain:

- **Long flags**: `--name bob` or `--name=bob`. **Short flags**: `-n bob`,
  `-nbob` or `-n=bob`. Give `""` for a flag with no short form.
- **Bools** take no value: `--loud` sets true, `--loud=false` or
  `--no-loud` sets false. Short bools combine, `-lv` is `-l -v`, and a
  value flag may end a cluster: `-lc5`.
- **Positional arguments** may be mixed with flags. `--` ends the flags,
  and a lone `-` is a positional argument (the usual "read stdin"). The
  last occurrence of a flag wins, except a list flag, which collects them.
- A value flag takes the next token as its value even if it starts with
  `-`, so `--offset -5` works. A positional argument that looks like a flag
  needs a `--` before it.

`parse` takes the list exactly as `proc.args()` returns it and skips element
0, the program name. The positionals come back without it, so a subcommand
parses what its parent left with the same call:

```slang
let global = flags.new("tool", "");
global.add_bool("verbose", "v", false, "chatty output");
global.stop_at_first_arg();                  // "push --force" is not ours
let g = global.parse_or_exit(proc.args());   // g.args() == ["push", "--force", "origin"]

let push = flags.new("push", "");
push.add_bool("force", "f", false, "overwrite");
let s = push.parse_or_exit(g.args());        // element 0, "push", is skipped
```

**Two kinds of failure.** What a user can type wrong (an unknown flag, a
missing or malformed value, a required flag left out) comes back as an
`err` from `parse`: bad data, so `result[_, str]`. What only a programmer
can get wrong (a duplicate or empty flag name, a short name longer than one
character, reading a flag that was never declared, `get_int` on a str flag)
panics, because no input can cause it and it should fail the first time the
program runs, not on the user's third flag.

**Why declare, then read.** Go's `flag.String` hands back a pointer that is
filled in later. slang has no references to locals, so the values live on the
`Parsed` result and are read by name. The declaring methods are `add_str` and
so on because `str`, `int`, `float` and `bool` are type keywords.

Not supported: flags that take several values in one occurrence,
`--flag value1 value2`; abbreviations of long names; environment-variable
fallbacks. Set a default from `proc.getenv` yourself when you want one.

#### `http`

HTTP/1.1 over `link` / `wire` / `until` / `fault`. Parse a request
from `bytes`, or `read` from a connection into a caller-sized `wire`
(the max request size). `read` takes the unconsumed prefix length and
returns `Incoming` with leftover compacted to the front of the wire,
so one connection can carry many requests. `write` serializes a
`Response` through an arena; `write_head` answers a HEAD request with the
head `write` would send -- `Content-Length` the length of the body GET
would carry, as RFC 9110 has it -- and no body. A request keeps its header block as it
arrived; `header(req, name)` looks it up case-insensitively. A body is framed by
`Content-Length` or by `Transfer-Encoding: chunked` (chunk extensions
ignored, trailers read and discarded). `wants_close` follows HTTP/1.1
keep-alive (and HTTP/1.0 close-by-default). A request with no header
lines at all (`GET / HTTP/1.0` and a blank line) is accepted.

`read` is the hot path, so it allocates only what the request it returns
holds: the path, one copy of the header block, the body when there is
one, and the `Request`/`Incoming` around them. The common methods (`GET`,
`HEAD`, `POST`, `PUT`, `PATCH`, `DELETE`, `OPTIONS`) and both versions come
back as literals, and `wants_close` decides from the header block in
place. A plain `GET` costs 6 GC allocations; `tests/run_tests.sh` holds it
to that.

Framing decides where a request ENDS, so it is a security boundary: if a
proxy in front and this server frame the same bytes differently, the
leftover is read as a second request the proxy never saw (request
smuggling). `read` and `parse` therefore refuse, rather than guess at:

- `Transfer-Encoding` together with `Content-Length`, or in an HTTP/1.0
  request;
- any coding but exactly `chunked` (no lists such as `gzip, chunked`);
- a repeated `Content-Length` or `Transfer-Encoding` header;
- a `Content-Length` longer than 18 digits, or not all digits;
- chunk-size lines over 1KB, sizes over 15 hex digits, bare LFs, chunk data
  not followed by CRLF, or trailers over 8KB.
- a method that is not an RFC 9110 token, so a quote, a backslash or a
  control byte such as ESC never reaches a handler or a log line inside
  the method.

**After `read` returns an error, close the connection** (the examples all
`return`). The error means this server could not tell where the request
ended, so it cannot tell where the next one begins either.

The writing side holds the same line. A CR or LF inside a header field
would end the line early, so what follows would become a header of its
own or the start of the body: response splitting, when a handler copies
request data into a header. `write` and `serialize` therefore write every
field (a `with_header` value, a raw `with_headers` line, `location`, the
content type, the status text) with CR and LF turned into spaces, the rule
Go's `net/http` applies. A clean field is written as it is, at no extra
cost. `httpc` does the same for the method and the request headers it
sends, and percent-encodes CR, LF, space and tab in the request target.
`http2`'s header encoder does the same for HTTP/2 fields.

Every response carries `Date` (RFC 9110 6.6.1): the current second, kept
by the runtime for all threads and copied into the response with no clock
read and no allocation; a handler's own `Date` is the one sent. A 1xx, 204
or 304 response is written with no `Content-Length` and no body, whatever
the `Response` holds (8.6 forbids the header on 1xx and 204, and on a 304
unless it equals the 200's; body bytes there would be read as the start of
the next response). `http2` follows the same rules. A prebuilt static
rendering (`static_render`) ends its header block with
`static_date_line()`, whose date `write_static` refreshes on every send;
a rendering built elsewhere gets the same by ending its headers with that
line.

```slang
import "http";

fn serve(c: link) {
    let ra = arena_new(16384);
    let sa = arena_new(16384);
    let buf = ra.wire(8192);
    let filled = 0;
    while true {
        let rr = http.read(&mut c, buf, filled, until_never());
        guard let got = rr else { return; }
        let wr = http.write(&mut c, http.ok_text(got.req.path), &mut sa,
                            until_never());
        guard let _n = wr else { return; }
        sa.reset();
        if http.wants_close(got.req) { return; }
        filled = got.filled;
    }
}
```

See `examples/httpd/` for a listener loop on this package.

In a program that asks `proc.shutdown_requested()`, every thread starts
with `SIGTERM`/`SIGINT` blocked, and one dedicated thread receives them
with `sigwait` — so no signal lands on a worker thread mid-request, and
whichever thread a blocked `accept()` is parked on, the runtime wakes it.
There's a narrow startup race inherent to this: a signal that arrives in
the brief window before `main()` blocks the signals gets the OS's default
disposition (immediate termination) instead of graceful handling, same as
any signal-handling program.

#### `template`

HTML templates that escape each value for where it lands, and plain-text
templates for email bodies and other text. The syntax is Go's
(`{{ .field }}`, `if`, `range`, `with`, `define`, pipelines), and so is the
safety model: escaping is decided by the HTML around each action when the
template is parsed, not by the caller remembering to escape.

```slang
import "template";

gc struct Item { name: str, url: str, price: int }
gc struct Page { title: str, items: [Item], user: str }

let r = template.parse("page",
    "<h1>{{ .title }}</h1>" +
    "<ul>{{ range $i, $it := .items }}" +
    "<li><a href=\"{{ $it.url }}\" title=\"{{ $it.name }}\">{{ add $i 1 }}. {{ $it.name }}</a></li>" +
    "{{ else }}<li>nothing yet</li>{{ end }}</ul>" +
    "<script>const user = {{ .user }};</script>");
guard let t = r else |e| { panic(e); }      // syntax and context errors, with line numbers
let html = template.render(t, page);                       // result[str, str]

template.add(t, "layout", "<html><body>{{ template \"page\" . }}</body></html>");
template.render_named(t, "layout", page);

let mail = template.parse_text("welcome", "Hi {{ .name }},\n{{ range .items }}- {{ .name }}\n{{ end }}");
```

Each action is escaped for its context:

| Where | What the value becomes |
|---|---|
| text, quoted attribute | `& < > " '` as character references |
| URL attribute (`href`, `src`, `action`, …), at the start | only `http`, `https`, `mailto`, `tel` or a relative URL; anything else, `javascript:` above all, becomes `about:invalid#blocked` |
| later in a URL | percent-encoded (`/search?q={{ .q }}`) |
| `<script>`, `on*` attributes | a JavaScript literal (JSON), `<` `>` `&` `'` as `\u` escapes |
| inside a JS string | escaped as string content, whatever the quotes |
| `<style>`, `style` attributes | letters, digits and `# % . , -` only, else `ZgotmplZ` |

Refused when the template is parsed: an action in a tag or attribute
name, in an unquoted attribute value, in an HTML or JavaScript comment,
and branches of an `if` or `range` that leave the HTML in different
states (`{{ if .x }}<a href="{{ end }}`). `{{ .html | raw }}` writes
trusted HTML unescaped in text, and escapes it anywhere else.

**Data** is any value `json.encode` takes: a struct's fields are `.name`,
a list ranges, a map's keys are fields (ranged in sorted key order).
A missing field is an error, not an empty string, so a typo does not
render as silence; use `if`, `with` or `default` for data that may be
absent.

**Language.** `{{ if }}`/`{{ else if }}`/`{{ else }}`, `{{ with }}`,
`{{ range }}` (with `$i, $x :=` and `{{ else }}` for empty), `{{ $x := … }}`
and `{{ $x = … }}` with block scope, `$` for the root, pipelines
(`{{ .name | upper }}`), parentheses (`{{ len (index .items 0).tags }}`),
`{{/* comments */}}` and `{{-`/`-}}` to trim whitespace, `{{ define }}`
and `{{ template "name" . }}` (nested up to 64 deep). Functions: `eq ne
lt le gt ge`, `and or not` (short-circuit, as Go's), `len index default
join upper lower trim add sub`, `print printf` (`%s %v %d %f %.2f %q %x
%t`), `json urlquery raw`. An unknown function or variable is a parse
error.

**Cost.** Parsing and escape analysis happen once; a `Template` is safe
to render from many tasks at once. Rendering encodes the data with
`json.encode` and indexes it with `encoding.json_tape` (one C pass, no
allocation per value), resolves variables to slots at parse time, and
escapes with `strings.escape_html`/`escape_js`, which return their input
unchanged when nothing needs escaping. A 100-row table page (25 KB, six
actions a row) rendered in about 0.27 ms, against about 0.53 ms for Go's
`html/template` on the same page (Apple M1 Pro, `bench/pkg/tmpl`).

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

## Testing

Tests live next to the code they test, Go-style: files named `*_test.sl`
hold functions named `test_*`, taking nothing and returning nothing, which
fail through `assert` or `panic`.

```slang
// calc_test.sl
fn test_add() {
    assert(add(2, 3) == 5);
}

fn test_clamp() {
    let got = clamp(15, 0, 10);       // private functions are reachable:
    assert(got == 10, "got " + to_str(got));   // tests are in the package
}
```

```sh
slangc test                 # the package in the current directory
slangc test path/to/pkg     # another one
slangc test --run clamp     # only tests whose name contains "clamp"
slangc test -v              # a line for every passing test too
```

A passing test prints nothing; a failure prints its message and location;
the last line counts them. A run where everything passes is one line:

```
FAIL test_clamp (30us)
     got 15 at calc.test_clamp:7
FAIL: 1 of 2 failed (190us)
```

```
ok: 2 passed (190us)
```

- **Each test runs in its own task**, so a failing test is reported with
  its message and location and the run carries on. Tests run one at a
  time, so output stays in order.
- **`*_test.sl` files never reach a normal build.** Test helpers can't leak
  into a program, and a test file's imports can't add link flags to one.
- **Pinned dependencies work.** The runner is generated in a temporary
  directory, but its pins come from the project of the package under test,
  so a package that imports a `slang.project` pin runs its tests like any
  other (after `slangc get`).
- **Programs are testable too.** When the package is a program rather than
  a library, `slangc test` does not run its top-level statements: the test
  runner is `main`. Functions, structs and methods are all there.
- Exit status is 0 when every test passes, 1 when any fails, and 2 when the
  tests cannot be run (a `test_` function with parameters, say). A package
  with no test files exits 0 and says so.
- `--keep` keeps the generated runner and prints where it is.
- `--race` (or `SLANG_RACE=1`) builds with ThreadSanitizer
  (`-fsanitize=thread`) to detect data races across concurrent `spawn`
  tasks, in both `slangc test --race` and `slangc --race` / `slangc --run --race`.

## Tooling

slang ships its everyday engineering tools either directly inside `slangc`
and the standard library (`runtime`) or as companion open-source tools in
the ecosystem, so teams can test, race-check, profile, format, and inspect
production binaries without wiring together external toolchains.

| Tool | Role | Entry point |
|---|---|---|
| Compiler, deps & docs | Compile to C/native binary, fetch `pkg` pins, query stdlib signatures, JSON diagnostics | `slangc` (`new`, `get`, `doc`, `--run`, `--dev`, `--json`) |
| Test runner | Package-level task-isolated tests with filtering and verbose timing | `slangc test` (`-v`, `--run <pat>`, `--keep`) |
| Data-race detector | ThreadSanitizer across M:N `spawn` tasks and OS workers | `slangc test --race`, `slangc --race`, `SLANG_RACE=1`; `--warn-races` at compile time |
| Profiler & task dumps | Live green-task snapshot (`SIGQUIT`), 100 Hz CPU profiler, sampled allocation/heap profiler, `/debug/pprof/` text handler | `import "runtime"`, `kill -QUIT <pid>` |
| Runtime & memory checks | Leak check at exit, scheduler stats, worker count and time slice | `--mem-verify`, `SLANG_SCHED_STAT`, `SLANG_WORKERS`, `SLANG_PREEMPT_QUANTUM_MS` |
| Language server & formatter | Diagnostics, hover, goto-definition, completion, inlay hints, semantic tokens, deterministic formatting | [`slanganalyser`](https://github.com/dolphlabs/slang-analyser) (`slang.project`) |
| Backend CLI & arch linter | Scaffold layered services, fast live watch reloads, enforce architectural rules, run migrations | [`zokor_cli`](https://github.com/dolphlabs/zokor_cli) (`zokor newcomp`, `watch`, `check`) |
| Schema code generators | Generate typed `.sl` structs/codecs from GraphQL SDL or `.proto` definitions | [`graphqlc`](https://github.com/dolphlabs/graphql), [`protoc-gen-slang`](https://github.com/dolphlabs/grpc) |

### Compiler CLI & JSON diagnostics

```sh
slangc new billing              # scaffold slang.project, main.sl, .gitignore
slangc get                      # fetch git pkg dependencies and write slang.lock
slangc main.sl --dev --run      # fast unoptimized edit-run loop (rebuilds about 30x faster)
slangc main.sl -o billing       # optimized native binary (-O3)
slangc main.sl --target linux-amd64 --static -o billing-linux   # static Linux binary (uses zig cc if installed)
slangc main.sl --target linux-arm64 --static --sysroot /opt/arm64-sysroot -o billing-arm64
slangc main.sl --emit-c         # write main.gen.c without invoking cc
slangc main.sl --json           # emit compile errors as JSON lines on stderr
slangc doc httpc client_post    # query signatures and docstrings offline
```

Cross-compiling uses `zig` (`zig cc -target <triple>`) automatically when on `PATH` or in `$SLANG_CACHE/zig/zig` (`~/.cache/slang/zig/zig`), falling back to `<triple>-gcc` for Linux targets or an explicit `--cc` / `SLANG_CC`. Note that static linking (`--static`) targets Linux (e.g. `linux-amd64` -> `x86_64-linux-musl`, `linux-arm64` -> `aarch64-linux-musl`); programs importing `crypto`, `sql`, or `compress` require target headers/archives via `OPENSSL_DIR` or `--sysroot`.

`--json` outputs one compact JSON object per error so agents and editors
can fix every file in one pass:

```json
{"file":"main.sl","line":14,"severity":"error","message":"undefined variable 'summ' (did you mean 'sum'?)"}
```

### Test runner & data-race detection

`slangc test` compiles all `*_test.sl` files alongside a package, runs
every `test_*` function in its own green task, and prints one summary
line when everything passes:

```sh
slangc test                     # run tests in the current package
slangc test -v --run retry      # verbose timing for tests matching "retry"
slangc test --race stdlib/net   # compile & run tests under ThreadSanitizer
slangc main.sl --race --run     # run a full binary with race detection enabled
SLANG_RACE=1 ./slangc app.sl --run
```

Under `--race` / `SLANG_RACE=1`, `slangc` compiles with `-fsanitize=thread`
and links runtime task-switch annotations (`sl_tsan_*`) so TSan tracks
green tasks accurately when they migrate across worker OS threads:

```slang
// counter_test.sl
fn worker(mtx: mutex, ch: chan[int]) {
    mutex_lock(mtx);
    // critical section protected across spawned tasks
    mutex_unlock(mtx);
    chan_send(ch, 1);
}

fn test_concurrent_handoff() {
    let mtx = make_mutex();
    let ch: chan[int] = make_chan(2);
    spawn worker(mtx, ch);
    spawn worker(mtx, ch);
    assert((chan_recv(ch) ?? 0) + (chan_recv(ch) ?? 0) == 2);
}
```

### Race warnings

`--race` finds a race that happens while the program runs. `--warn-races`
looks at the source instead, and warns where nothing keeps two tasks apart:

```sh
slangc main.sl --warn-races
slangc test --warn-races
```

```slang
gc struct Store { items: map[str]int, lock: mutex }

fn put(s: Store, k: str, v: int) {
    mutex_lock(s.lock);
    defer mutex_unlock(s.lock);
    s.items[k] = v;
}
fn size(s: Store) -> int {
    return len(s.items);
}
```

```text
store.sl:9: warning: 'items' is read without 'lock', which is held where it is written at line 6; another task may be using it
```

It warns when:

- a field that is written with its struct's `mutex` held is used without it.
  Reading a number or a `bool` that way is allowed.
- a list, map or `gc struct` goes to a task that changes it with no mutex
  held, and another task, or the function that started the task, uses it
  too before it waits (`join_wait`, `chan_recv`, `select`).

If a use is meant, say why on its line:

```slang
return len(s.items);   // unguarded: only the debug page shows it
```

It is off by default, does not stop the build, and leaves out the standard
library (`--warn-races=all` includes it). **No warning does not mean no
race**: it does not follow a value through a channel, a function value or
another object, so keep testing with `--race`.

### Profiling & live task dumps (`pprof` & `SIGQUIT`)

Every compiled slang binary ships built-in task inspection and sampling
profilers without extra daemons:

- **Signal dump (`SIGQUIT` / `Ctrl-\`)**: sends a live snapshot of all
  running, runnable, and parked tasks with wait reasons (`chan send`,
  `chan recv`, `mutex`, `select`, `join`, `sleep`, `net io`, `blocking call`) and `.sl`
  source file/line locations to `stderr` without terminating the process
  (set `SLANG_SIGQUIT_EXIT=1` to exit immediately after dumping):

```sh
kill -QUIT <pid>
```

```text
# tasks: total=4 running=1 runnable=0 parked=3 workers=4
task 12 [parked: chan recv] src/worker.sl:18 (handle_job)
```

- **HTTP `/debug/pprof/` endpoints**: use `runtime.pprof_text(path)` from
  `stdlib/runtime` to serve `/debug/pprof/`, `/debug/pprof/tasks`,
  `/debug/pprof/heap`, `/debug/pprof/cpu?ms=500` (100 Hz `SIGPROF`
  sampling, 10..60000 ms), and `/debug/pprof/stats`:

```slang
import "http";
import "net";
import "runtime";
import "strings";

fn handle_pprof(cfd: i32, raw_req: bytes) {
    guard let req = http.parse(raw_req) else {
        net.close(cfd);
        return;
    }
    if strings.has_prefix(req.path, "/debug/pprof") {
        let rr = runtime.pprof_text(req.path);
        guard let body = rr else let err_msg = err_of(rr) {
            let hdr = "HTTP/1.1 404 Not Found\r\nContent-Length: " +
                      to_str(len(err_msg)) + "\r\nConnection: close\r\n\r\n";
            let _ = net.send(cfd, to_bytes(hdr + err_msg));
            net.close(cfd);
            return;
        }
        let hdr = "HTTP/1.1 200 OK\r\nContent-Length: " +
                  to_str(len(body)) + "\r\nConnection: close\r\n\r\n";
        let _ = net.send(cfd, to_bytes(hdr + body));
    }
    net.close(cfd);
}
```

- **Programmatic & env controls**: call `runtime.task_dump()`,
  `runtime.cpu_profile(duration_ms)`, `runtime.heap_profile()`, and
  `runtime.stats()` in code. Tune allocation profiling overhead with
  `SLANG_ALLOC_PROFILE_RATE` (bytes per sample, default `524288` = 512 KB).

### Runtime diagnostics

| Environment variable | Purpose |
|---|---|
| `SLANG_WORKERS=n` | Override worker OS thread pool size (default derives from CPU affinity / container quota) |
| `SLANG_PREEMPT_QUANTUM_MS=n` | Async task preemption time slice in milliseconds |
| `SLANG_SHARED_CYCLES=0` | Turn off the collector of reference cycles among objects tasks share; such cycles then leak |

### Editor LSP & formatter (`slanganalyser`)

[`slanganalyser`](https://github.com/dolphlabs/slang-analyser) is the
Rust-based Language Server Protocol (`--stdio`) and deterministic
formatter (`slang_fmt`) for `.sl` workspaces rooted at `slang.project`:

- **VS Code / Cursor / Windsurf**: install `dolphlabs.slang-analyser`
  from the Marketplace or Open VSX (auto-downloads SHA-256-verified
  binaries, with optional `slang.serverPath` override).
- **Neovim 0.11+**: install `slanganalyser` (`cargo install --path crates/slanganalyser`)
  on `PATH` and register the client for `.sl` files:

```lua
vim.filetype.add({ extension = { sl = "slang" } })
vim.lsp.config("slanganalyser", {
  cmd = { "slanganalyser" },
  filetypes = { "slang" },
  root_markers = { "slang.project", ".git" },
})
vim.lsp.enable("slanganalyser")
```

Provided LSP features: live type diagnostics, hover signatures/docs,
goto-definition, completion, inlay hints, semantic tokens, and formatting.

### Companion CLI & codegen (`zokor_cli`, `graphqlc`, `protoc-gen-slang`)

For web services built with [**zokor**](https://github.com/dolphlabs/zokor),
install [`zokor_cli`](https://github.com/dolphlabs/zokor_cli):

```sh
zokor newcomp billing --db pg   # layered service with domain/service/store/server + auth
cd billing && slangc get
zokor watch                     # FSEvents/inotify rebuilds with SLANG_DEV=1 & atomic swap
zokor add feature invoices --entity invoice
zokor add route invoices POST /invoices create_invoice
zokor check --json              # enforce layer boundaries, pure domain, config & zokor.rules
zokor migrate                   # run pending SQL migrations against DATABASE_URL
```

Schema-first code generators emit plain `.sl` structs and codecs ahead of
time (with no runtime reflection):

```sh
# GraphQL SDL -> typed slang structs & resolvers (checks CI freshness with -check)
graphqlc -schema schema.graphql -out src/generated/schema.gen.sl

# Protobuf / gRPC -> typed messages & HTTP/2 unary RPC bindings
protoc --plugin=protoc-gen-slang=./bin/protoc-gen-slang \
  --proto_path=proto --slang_out=src/generated proto/user.proto
```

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

## Known limitations

- A plain `struct` cannot hold itself through an `opt` (or a `result`):
  both are held by value, so the type would be infinitely large, and the
  compiler says so. Make it a `gc struct`, which is a pointer -- that is
  how a linked list is written (`gc struct Node { v: int, next:
  opt[Node] }`).

- Block scoping: a `let` inside `if`/`else`/`while`/`for` is not
  visible afterwards. Loop bindings (`for i in ...`) are scoped to
  the loop. Redeclaring a name in the same scope is an error;
  inner blocks may shadow. `guard let` still binds for the rest of
  its enclosing block.
- Strings are immutable; concatenation allocates. A string is freed
  when its last reference goes.
- Package globals require constant-literal initializers, and cannot be
  reassigned. A package-level `bytes` is one value shared by every use:
  `G[0] = 65` (or a function handed `G` that writes to it) changes it
  for everyone, as for any `bytes` held in two places.
- Implicit returns only apply to the last statement of a function
  body; `if` and `{}` blocks are statements, not expressions yet.
- No closures. Functions are values (`fn(int) -> int`), but they
  capture nothing — a function value always names a top-level
  function, never an environment. `break`/`continue` work inside
  loops.
- Package-level lists are not supported yet (scalars and bytes are).
- Map keys are limited to integers, `str`, `bool` and enums.
- No data-race protection: `spawn` gives you real concurrency and
  per-task failure isolation. References cannot leave their task, but
  nothing checks what tasks share. Mutating a shared struct/list/map from
  more than one task is on you, same as Go or Java — `mutex` is available
  for it. `--warn-races` and `--race` find some of the places that need
  one, not all.
- Under `--race` a task cannot recurse much past 65,000 frames:
  ThreadSanitizer keeps each thread's call stack in a fixed buffer of
  65,536 entries and overruns it silently. Other builds grow the stack
  as deep as memory allows.
- A closed channel's recv arm in a `select` is ready forever (see
  Concurrency above), and there is no nil channel to switch it off with:
  put a `when` guard on the arm. `case after(ns)` and `case
  until(deadline)` are the timeout arms.
- `defer` is function-scoped and call-only (`defer close(fd);` or
  `defer conn.close();`): there are no `defer { ... }` blocks or
  closures, no `defer` at top level or inside loops (extract a helper
  function), and deferred calls cannot borrow inner-block locals.
  Mutexes are not recursive (locking one twice from the same task is
  a checked error, not a hang).
- TLS: a server's session resumption can be turned on or off
  (`tls_ctx_session_cache`), not tuned further, and it is always off with
  mTLS. Handshake and send/recv park;
  `getaddrinfo` in `tls_dial` parks the task while a dedicated
  thread resolves. mTLS (`tls_ctx_require_client` /
  `tls_ctx_use_cert`) and SNI extra certs (`tls_ctx_add_sni`) are
  supported.
- JSON: no dynamic/unknown-shape decoding (every decode target is a
  concrete slang type known at compile time — see the `json` section
  above); struct fields map to their field names by default unless
  tagged with `` `json:"wireName,omitempty"` `` / `` `json:"-"` ``.
  `bytes` fields are base64 strings (RFC 4648).
- `proc`: only `SIGTERM`/`SIGINT` are handled (there's no general
  signal-registration API), and only in a program that calls
  `proc.shutdown_requested()`; a second signal always ends it. A
  signal that arrives in the narrow window before `main()` takes them
  over gets the OS's default disposition (immediate termination).
  `proc.wait_idle()` parks until `proc.active_tasks()` is zero.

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

## Roadmap ideas

- If/block expressions (`let max = if a > b { a } else { b }`)
- Range `.step(n)`
- A bytecode VM mode for fast iteration without invoking `cc`
- Callback function pointers (C calling back into slang)

## Funding

If you use slang or want to support ongoing development, you can fund the
project at <https://flossafrica.com/m/xlaez>.

## License

slang is released under the [MIT licence](LICENSE). The compiler splices its
runtime into every program it produces; that runtime is covered by the same
licence, and keeping the copyright notice with it is the only condition.

A program you build links OpenSSL, SQLite or zlib from your system only if it
uses the package that needs it, and those libraries keep their own terms: see
[THIRD_PARTY.md](THIRD_PARTY.md).

Contributions are welcome: see [CONTRIBUTING.md](CONTRIBUTING.md) and the
[Code of Conduct](CODE_OF_CONDUCT.md). To report a vulnerability, read
[SECURITY.md](SECURITY.md); please do not open a public issue for one.
