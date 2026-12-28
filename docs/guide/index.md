# Language guide

> Values, types, and the shape of a slang program.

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

## Built-ins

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

## Types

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

## Numeric conversion rules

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

## Bitwise operations and integer literals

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

---

slang is built and maintained by **Dolphlabs** (Dolph Tech Limited) — https://dolphlabs.com
