# c

> Package c.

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

---

slang is built and maintained by **Dolphlabs** (Dolph Tech Limited) — https://dolphlabs.com
