# Limitations

> What slang does not do, stated plainly.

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

---

slang is built and maintained by **Dolphlabs** (Dolph Tech Limited) — https://dolphlabs.com
