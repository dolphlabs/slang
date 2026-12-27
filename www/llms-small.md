# slang in one page

> slang is a statically typed language for servers, with Go-like
> simplicity. It compiles to C, so programs are fast and small. It has green
> threads, channels, automatic memory management (reference counting, no
> collector pauses), generics, and no exceptions, nulls,
> closures or interfaces. This page is enough to write correct slang. Every
> code block below compiles and runs as shown; the test suite checks that.

Commands: `slangc main.sl --run` (compile and run), `slangc main.sl -o app`
(build), `slangc new app` (new project), `slangc test` (run `*_test.sl`),
`slangc get` (fetch pinned packages). Errors read `file.sl:12: error: ...`,
list the first error of every function in one compile, and often end with
`(did you mean 'x'?)`; `--json` gives one JSON object per error. Package
APIs: `slangc doc http` lists a package's signatures with their comments,
`slangc doc builder.Str` shows one item in full, `slangc doc http header`
lists just the items matching "header" (also `/packages/<name>.md`
and `/api.json` on the docs site). HTTP services: use the zokor framework
and its own `llms-small.txt`.

## Basics

```slang
// Top-level statements are the program; functions may come in any order.
let n = 10;                  // int (64-bit); every `let` can be reassigned
let pi = 3.14;               // float
let name = "slang";          // str (UTF-8)
let ok = true;               // bool
n = n + 1;
n += 1;                      // compound assignment
let half = n / 2;            // int / int is integer division
let small = n as i32;        // narrowing needs `as`
// time.mono() is a `duration` (ns), never an int: `d as int` for a count
println("${name} has ${n} and ${half}");   // interpolation: any expression
println("\x1b[1mbold\x1b[0m \u00e9 \u{1F600}");     // escapes: \xHH byte, \uXXXX / \u{..} code point
println("also " + name + " " + n);         // + converts scalars to str

fn add(a: int, b: int) -> int {
    return a + b;
}

fn sign(x: int) -> str {
    if x < 0 {
        return "negative";
    } else if x == 0 {
        return "zero";
    }
    return "positive";
}

for i in 0..3 { print(i); }   // 0 1 2 (exclusive); 1..=3 is inclusive
println("");
let k = 0;
while k < 2 { k += 1; }
println(add(small, 1) + k);
println(sign(-5));
let code = 404;
let label = switch code {
    case 200, 201 { "ok" }
    case 404 { "missing" }
    default { "other" }
};
println(label);
```

Semicolons end statements. No `var`, `const`, `null` or `nil`. Fixed-width
ints: `i8..i64`, `u8..u64`; `f32`. Casts go through `as`. Trailing commas are
allowed in literals, calls, parameters, type/lifetime lists, and `case` labels.

## Lists, maps, bytes

```slang
let xs = [3, 1, 2];                  // [int]
let names: [str] = [];               // an empty literal needs a type
push(xs, 4);
let last = pop(xs);
xs[0] = 9;                           // bounds-checked
for x in xs { print(x); }
for i, x in xs { print(i); }         // index first; also over bytes and str
for b in "hé" { print(b); }          // a str's bytes as ints, no copy
println(" len=${len(xs)} last=${last}");
let part = xs[0..2];                 // slice

let ages: map[str]int = {"ada": 36};
ages["alan"] = 41;                   // insert or overwrite
if has(ages, "ada") { println(ages["ada"]); }
del(ages, "alan");
for key, v in ages { println(key + "=" + to_str(v)); }   // insertion order

let raw = b"hi";                     // bytes: binary-safe
println(len(raw));
println(to_str(b"a\x00b"));          // a, U+FFFD, b: a str holds no zero byte
println(inspect(part));              // [9, 1]; println only takes scalars
push(names, "x");
```

A missing map key is a runtime error: check with `has` first. Build large
strings with `import "builder";` (`builder.new_str().write(..).finish()`), not
`+` in a loop, which is quadratic.

## Structs, methods, enums, generics

```slang
struct Point { x: int, y: int }          // value: assignment copies

impl Point {
    fn sum(self: Point) -> int { return self.x + self.y; }
}

gc struct Account {                      // heap object: shared by reference
    id: int,
    owner: str,
    tags: [str],
}

enum Status { Pending, Paid, Shipped }

enum Shape {
    Point,
    Circle(float),
    Rect(float, float),
}

struct Box[T] { v: T }

fn first[T](xs: [T]) -> T { return xs[0]; }   // T is inferred at the call

let p = Point { x: 1, y: 2 };            // every field, exactly once
println(p.sum());
let a = Account {
    id: 1,
    owner: "ada",
    tags: ["admin",],
};
let alias = a;
alias.owner = "grace";                   // a.owner is now "grace" too
println(a.owner);
let s = Status.Paid;
println(s);                              // Paid
switch s {
    case Status.Pending { println("wait"); }
    case Status.Paid, Status.Shipped { println("done"); }
}
let sh = Shape.Rect(3.0, 4.0);
let area = switch sh {
    case Shape.Point { 0.0 }
    case Shape.Circle(r) { 3.14 * r * r }
    case Shape.Rect(w, h) { w * h }
};
println(area);
println(Box { v: 41 }.v + 1);
println(first(["a", "b"]));
```

`pub` exports a function, type, method or constant from its package. A
`switch` on an enum must cover every variant (binding payloads with
`Variant(x, _)`) or have `default`.

## Errors: opt, result, guard let, ??

```slang
fn find(ids: [int], want: int) -> opt[int] {
    for i in 0..len(ids) {
        if ids[i] == want { return some(i); }
    }
    return none;
}

fn parse_port(s: str) -> result[int, str] {
    guard let port = to_int(s) else |e| {
        return err("PORT: " + e);
    }
    if port < 1 || port > 65535 {
        return err("PORT out of range: " + to_str(port));
    }
    return ok(port);
}

let idx = find([4, 5, 6], 5) ?? -1;      // ?? gives a default on none/err
println(idx);
guard let port = parse_port("8080") else {
    println("bad port");
    exit(2);                             // guard's else must leave the scope
}
println(port);
let bad = parse_port("x");
if let p = bad {                         // if let: handle both, carry on
    println(p);
} else |e| {
    println(e);                          // PORT: not a base-10 integer
}
```

Absent data is `opt[T]`; bad data is `result[T, str]` with a reason; a
failing network or file operation is `result[T, fault]` (timeout, reset,
closed, refused, io). There are no exceptions. `assert(cond, msg)` and
`panic(msg)` end the current task with the message and location. A guard's
`else` must leave the scope (`return`, `break`, `continue`, `exit`, `panic`,
or a function of yours that always exits); `if let` is for when both
outcomes carry on, and each of its bindings lives only in its branch. A bare
`none`, `err(..)`, `[]` or `{}` takes its type from where it goes: an
annotated binding, a parameter, a return type, a field, or the list or map
it sits in (`let xs: [opt[int]] = [some(1), none];`).

## Concurrency

```slang
fn worker(jobs: chan[int], results: chan[int]) {
    while true {
        let j = chan_recv(jobs);             // opt[int]: none once closed
        guard let n = j else { return; }
        chan_send(results, n * n);
    }
}

fn square(n: int) -> int { return n * n; }
fn bump_locked(m: mutex, v: int) -> int {
    mutex_lock(m);
    defer mutex_unlock(m);
    return v + 1;
}

let jobs: chan[int] = make_chan(16);
let results: chan[int] = make_chan(16);
for w in 0..4 { spawn worker(jobs, results); }
for n in 1..=5 { chan_send(jobs, n); }
chan_close(jobs);
let total = 0;
for i in 0..5 { total += chan_recv(results) ?? 0; }
println(total);                              // 55

let h = spawn square(7);                     // join[int]
let r = join_wait(h);                        // result[int, str]; err if it panicked
println(r ?? -1);

let m = make_mutex();
total = bump_locked(m, total);               // defer unlocks before return
```

`spawn f(args)` runs `f` on a green thread; arguments are evaluated first and
nothing is captured. Blocking calls (`chan_recv`, `net.*`, `time.sleep`) park
the task, not the OS thread, so there is no async/await. `select { case let v
= chan_recv(a) when open { .. } case chan_send(b, x) { .. } case after(ns) {
.. } case until(dl) { .. } default { .. } }` waits on channels or deadlines;
`when` skips an arm without evaluating its channel, value, or timeout.
Waiting calls take an `until`, an absolute deadline:
`until_of(time.mono() + ns)`, `until_never()`, `until_hit(u)` (passed?) and
`until_min(a, b)` (the earlier; an `until` cannot be compared directly).

## Functions as values

```slang
fn double(x: int) -> int { return x * 2; }
fn apply(f: fn(int) -> int, x: int) -> int { return f(x); }

let ops: map[str]fn(int) -> int = {"double": double};
println(apply(double, 4));
println(ops["double"](5));
```

A function value names a top-level function. There are no closures and no
lambdas: pass what a function needs as parameters. A method cannot be a
function value; wrap it in a plain function.

## Packages, JSON, environment

```slang
import "json";
import "proc";

gc struct User {
    name: str,
    age: i32,
    email: opt[str],                 // missing or null in JSON is none
}

let u = User { name: "ada", age: 36, email: none };
let text = json.encode(u);
println(text);
let r: result[User, str] = json.decode("{\"name\":\"bo\",\"age\":7}");
guard let back = r else |e| {
    println("decode: " + e);         // errors name the field
    exit(1);
}
println(back.name);
let home = proc.getenv("HOME") ?? "/";
println(len(home) > 0);
```

A package is a directory: its `.sl` files share one namespace. `import
"geometry";` finds `./geometry/`, then a standard package, then a `pkg` pin in
`slang.project` (`pkg name git <url> tag v1.2.0`, then `slangc get`). JSON
works on `struct` and `gc struct`; the decode target comes from the annotation,
and a `[T]` of a plain `struct` decodes into one buffer, not an object per item.
Struct fields take Go-style tags: `` `json:"wireName,omitempty"` `` renames and
omits empty values (`none`, `""`, `b""`, `[]`, `{}`, `false`, `0`), and
`` `json:"-"` `` skips on encode and zero-initializes on decode.
Package authors can add repeatable `exclude <dir>` lines to their own
`slang.project` to omit non-runtime directories from consumers' package caches;
a package must not import a directory it excludes.
Standard packages: `time net json proc fs os io log crypto sql pg mysql redis regex
strings unicode encoding compress math math/vec decimal rand builder byteutil flags sort
uuid http http2 httpc websocket runtime oidc acme lease balance memcache
envelope otp idempotency outbox msgpack cbor crdt singleflight resilience
multipart sse smtp trace metrics proxyproto protobuf pool context dns webauthn template
csv toml yaml cache nats s3 sigv4 x509 xml zip tar`.
`xml.parse(text)` gives the root `xml.Node` (`name`, `local`, `ns`, `attrs`, `children`);
`n.find("a/b")`, `n.find_all(path)`, `n.child_text("link")`, `n.attr("id")`; DOCTYPE refused.
`xml.element("a").set_attr("k", "v").add_text("t")` and `xml.write(n)` build one.
`zip.open(data)` lists `arc.entries` and `zip.read(arc, e)` inflates one (size and CRC
checked); `tar.parse(data)` gives `[tar.Entry]` with `.data`; both have `new_writer()`
and `safe_path(name)` (refuses `..`, absolute and drive paths: check before extracting).
`decimal` is exact money: `let r = decimal.parse("19.99")` (result), then
`decimal.add/sub/mul(a, b)` (opt: none past 38 digits), `decimal.div(a, b,
scale, decimal.Rounding.HalfEven)`, `decimal.format(d)`, `decimal.split(d, n)`.
Compare with `decimal.eq`/`cmp` (structs have no `==`). JSON writes a Decimal
field as an exact string; `pg.arg_decimal`/`pg.get_decimal` for numeric.
`strings` is byte-based (protocol text); `unicode` is for text people type:
`unicode.valid(s)`, `unicode.count(s)` (characters), `unicode.truncate(s, n)`,
`unicode.nfc(s)` before storing or comparing, `unicode.equal_fold(a, b)` for
case-insensitive matches (`"STRASSE"` equals `"straße"`). Transforms repair
invalid UTF-8 to U+FFFD.
`uuid.v7()` (time-ordered, for keys) and `uuid.v4()` return `result[str, str]`;
an id is a canonical lowercase `str`, `uuid.parse` canonicalizes any spelling.
`x509.parse_pem(pem)` / `parse_der(der)` give `[x509.Cert]` (names, SANs,
`not_after` unix s, key, fingerprint); `x509.verify(chain, x509.Verify { roots_pem,
host, at, purpose })`; `x509.csr(key_pem, req)`, `x509.self_signed(key_pem, req,
days)`. mTLS identity: `x509.parse_der(c.peer_certs())` on a TLS link.
`nats`: `let nc = nats.connect(url, deadline)`, `nats.publish(nc, subj, data)`,
`nats.subscribe(nc, subj)` then `nats.next_msg(sub, deadline)` (result of opt),
`nats.request(nc, subj, data, deadline)`, `nats.drain(nc, deadline)`;
reconnects and resubscribes by itself.
`s3`: `let c = s3.new_client(endpoint, region, key, secret)` (or
`s3.from_env(proc.getenv)`), `s3.put_object(c, bucket, key, data, ctype, dl)`,
`s3.get_object`, `s3.list_objects(c, bucket, prefix, "/", next, 1000, dl)`,
`s3.put_large` (multipart), `s3.presign_get(c, bucket, key, seconds)`.
Google Cloud Storage with HMAC keys: `s3.new_client("https://storage.googleapis.com",
"auto", key, secret)`. `sigv4` signs requests to any AWS service:
`let s = sigv4.new_signer(key, secret, region, "sqs")`, then
`sigv4.sign(s, method, host, path, query, headers, sigv4.payload_hash(body),
sigv4.amz_date_now())` gives the Authorization header.
`template`: `let r = template.parse(name, src)` (Go syntax: `{{ .f }}`, `if`,
`range $i, $x := .xs`, `with`, `define`, pipelines), then
`template.render(t, data)` (result; data is any `json.encode` value). HTML
is escaped by context at parse time (text, attributes, URLs, scripts,
styles); `parse_text` for email. A missing field is an error.
`websocket`: `let ws = websocket.dial(url, deadline)` (ws:// or wss://; `dial_with`
for `options()`: protocols, headers, `ping_every`, `compress`),
`websocket.send_text/send_binary(ws, x, deadline)`, `websocket.recv(ws,
deadline)` (result of opt Message; `m.kind` is `websocket.Kind.Text/Binary/Close`),
`websocket.close(ws, 1000, "", deadline)`. Pings are answered automatically.
`encoding.base32_encode/decode` (RFC 4648; decode takes either case, padded or
not), `base32hex_*`, and `crockford_encode/decode` for codes people type.
`csv.parse(text)` (result of `[[str]]`), `csv.to_maps(rows)` by header,
streaming with `csv.new_reader(o)`, `csv.feed(rd, chunk)`, `csv.next(rd)` (none:
feed more), `csv.end(rd)`; `csv.format(rows)` writes CRLF, quoted as needed.
`mysql` mirrors `pg`: `mysql.connect(url, dl)`, `mysql.query(c, sql, [mysql.arg_int(1)], dl)`
(`?` parameters, prepared and cached; one statement), `mysql.exec(c, sql, dl)` (text,
several statements), `mysql.rows_as(rows)`, `rows.last_insert_id`, `mysql.new_pool(url, n)`.
`crypto`: `seal(key, data, aad)`/`open` (AES-256-GCM, random nonce;
result), `hkdf_sha256(ikm, salt, info, n)`, `constant_time_eq(a, b)`,
`ed25519_sign/verify`, `ecdsa_p256_sign_sha256/verify_sha256` (raw r||s), `bcrypt_verify(pw, hash)` and
`scrypt(pw, salt, n, r, p, len)` (migrated hashes only; new ones are Argon2id),
`rsa_sign_sha256(pem, msg)`; verifiers return `result[bool, str]`.
`math` takes any numeric type and returns that type (`math.abs(x)` of an `i32`
is an `i32`): `math.sqrt`, `math.pi`, `math.round_to(x, 2)`, and for money
`math.checked_add(a, b)` / `math.checked_mul(a, b)`, an `opt` that is `none` on
overflow. `math/stats` (mean, median, stddev, quantile, correlation,
regression, streaming `running()`/`digest()`, distributions) and
`math/numtheory` (mod_pow, is_prime, factorize) are written over it.
`math/big`: `big.parse(s, 10)` (result of `Int`), `big.from_int(n)`, methods
`add/sub/mul/div/modulo/pow/mod_pow/gcd/cmp/format(base)` (div returns opt);
`big.rat_parse("1/3")` for exact fractions.
A/B tests: `stats.two_proportion_z(conv_a, n_a, conv_b, n_b).p_value`,
`welch_t(xs, ys)`, `chi_square_test(table)`, `wilson(k, n, 0.95)`,
`sample_size_proportions(p1, p2, 0.05, 0.8)`, `sprt(p0, p1, alpha, beta)`.
`math/finance`: `finance.npv(rate, flows)`, `irr(flows)` (result), `xirr`,
`pmt/pv/fv/nper(rate, n, ..)` with spreadsheet signs, `amortize(principal,
annual_rate, periods, per_year)` (decimal `[Payment]` to the cent),
`progressive`/`tiered` fees, `vwap`, `candles`.
`math/interp`: `interp.linear(xs, ys)`, `step`, `monotone` (no overshoot),
`spline` (each a result of `Curve`), then `c.at(x)`, `c.slope(x)`;
`interp.grid(xs, ys, values).at(x, y)` is bilinear.
`math/geo`: `geo.point(lat, lon)`, `geo.distance(a, b)` (metres),
`bearing`, `destination(p, bearing, m)`, `bounding_box(p, m)` + `in_box`,
`geohash(p, 7)`, `geohash_neighbors(h)`, `contains(polygon, p)`.
`math/optimize`: `optimize.brent(f, lo, hi, tol)` (a root; result of
`Root { x, fx, evals }`), `brent_min(f, a, b, tol)`, `integrate(f, a, b,
abs_tol, rel_tol)` (infinite bounds allowed); `_with(f, ctx, ..)` forms pass
data to `f(x, ctx)` since there are no closures.
`math/shard` maps keys to nodes stably: `shard.jump_str(key, n)`,
`shard.rendezvous(nodes).pick_str(key)` (opt index; `pick_n_str` for
replicas), `shard.ring(160)` with `add(name, weight)`/`get_str(key)`,
`shard.maglev(nodes, 65537).pick_str(key)`.
`math/sketch` estimates in fixed memory, mergeable across tasks:
`sketch.hyperloglog(14)` (`add_str`, `count`), `count_min(eps, delta)`,
`top_k(k)`, `bloom(n, fpp)`, `cuckoo(n)` (with `remove_str`),
`histogram(max, 7)` (`record`, `quantile(0.99)`, `buckets`), `reservoir(k, r)`.
`math/vec` is native bulk math on `[float]`/`[f32]`: `vec.dot`, `cosine`,
`distance`, `normalize` (in place), `vec.top_k_cosine(query, rows, dim, k)`
over rows stored back to back, `to_f32`, `quantize` (int8) and `dot_q`.
`rand` is seeded and non-cryptographic, for tests that replay:
`let r = rand.new(42); rand.below(r, 10); rand.between(r, 1, 6);
rand.shuffle(r, xs); rand.backoff(r, attempt, base, cap)`, `rand.normal(r)`
and `rand.exponential(r)`; every `math/stats` distribution has `.sample(r)`.
Secrets use `crypto.rand`.
The standalone `argon` package provides bounded Argon2id password hashing
with standard PHC strings; its native crypto calls require OpenSSL 3.2+.

## Calendar time: timez

```slang
import "timez";

let r = timez.utc(2026, 10, 13, 9, 30, 15, 0);    // result[Time, str]; err names the bad field
guard let t = r else |e| { println(e); exit(1); }
println(t.rfc3339());                              // 2026-10-13T09:30:15Z
println(t.http_date());                            // Tue, 13 Oct 2026 09:30:15 GMT
println(t.date().add_months(4).iso());             // 2027-02-13 (end-of-month clamps)
println(t.format("%a %d %b %Y %H:%M"));            // Tue 13 Oct 2026 09:30
println(timez.format_duration(timez.parse_duration("90m") ?? 0));   // 1h30m0s
let p = timez.parse_rfc3339("2026-10-13T11:30:15+02:00");
println((p ?? t).equal(t));                        // true: offsets are applied
```

`Time` is an instant (UTC), an RFC 3339 string in `json.encode`/`decode`
(`pg.arg_time(t)`, `pg.get_time(rows, r, c)` for `timestamptz`); `Date` a calendar day; durations are int
nanoseconds (`timez.MINUTE`, `"7d"` parses). Zones: `timez.load_zone("Europe/Berlin")`,
`t.in_zone(z).format("%H:%M %Z")`, `timez.zoned(z, y, m, d, h, mi, s,
timez.Disambiguation.COMPATIBLE)`. Tests: pass a `timez.fixed_clock(t)` and
`advance` it. Cron: `timez.parse_cron("0 9 * * MON-FRI")` then
`.next_after(t, zone)`.

## Tests

Tests live next to the code in `*_test.sl`, as `fn test_*()` that fail
through `assert` or `panic`. They can reach private functions. `slangc test`
runs them and prints only failures and a count (`-v` lists every test);
`--run name` filters.

```slang
fn clamp(v: int, lo: int, hi: int) -> int {
    if v < lo { return lo; }
    if v > hi { return hi; }
    return v;
}

fn test_clamp() {
    assert(clamp(15, 0, 10) == 10, "got " + to_str(clamp(15, 0, 10)));
    assert(clamp(-1, 0, 10) == 0);
}

test_clamp();
println("ok");
```

## Golden path (zokor + slanganalyser)

- Backend services pair `slangc` with `zokor` + `zokor_cli` + `slanganalyser` (LSP anchored on `slang.project`).
- Scaffold & grow: `zokor new <name>` or `zokor newcomp <name> --db memory|pg`, `slangc get`, `zokor add feature <name>`, `zokor add route <feature> <METHOD> <path> <handler>`.
- Iterate & verify: `zokor watch` (fast dev builds), `zokor check [--json]` (architecture/import/config/`zokor.rules` enforcement), `zokor migrate`, `slangc test .`, `slangc main.sl -o app`.

## Mistakes that cost a retry

- `println(list)`: use `println(inspect(list))`.
- `let xs = [];` or `let m = {};`: annotate, `let xs: [int] = [];`.
- `m[k]` on a missing key panics: check `has(m, k)`.
- A closure or lambda: write a top-level function and pass its state in.
- `return` between `mutex_lock` and `mutex_unlock`: use `defer mutex_unlock(m);` inside a `fn`.
- `defer { ... }` or `defer` in a loop/top-level: `defer` takes a call/method inside a `fn`, never blocks/closures or loops (extract a helper `fn`).
- A `guard` whose `else` falls through is rejected: leave the scope, or use
  `if let v = x { .. } else { .. }` when both paths continue.
- `let v = chan_recv(c);` is `opt[T]`: unwrap with `guard let` or `??`.
- Mixing `i32` and `int`: widening is implicit; narrowing needs `as`.
- A C function that takes a struct: declare the struct `extern struct`, start it
  from `let t: T = c.zero();` (`import "c";`), pass `&mut t` where C wants a pointer.
- A C function that takes a callback: type it `cb: extern fn(rawptr, i32) -> i32` and
  pass a top-level `fn` by name. State goes through the `void *`: `let h = c.hold(x);`,
  `let x: T = c.get(ctx);` inside, `c.drop(h);` after. A callback that waits needs
  `blocking extern fn`.
- `include "sqlite3.h";` checks the file's extern declarations against the header;
  always add it. Names that differ take a tag: `extern struct T `c:"struct t"` { a: i32 `c:"t_a"` }`.
- `slangc bind sqlite3.h --link sqlite3 -o sqlite/sqlite.sl` writes a header's functions,
  structs and constants as a package. Prefer it to writing declarations by hand.
- C, Python or Go calls slang: give an `extern fn` a body and build with
  `slangc x.sl --lib shared -o libx` (or `static`), which writes `x.h` too. Return
  `result[T, str]`: C gets 0 or 1 with `out` and `err`, and a panic is the error.
  No top-level statements in a library; C frees strings with `x_free`.
- A plain `struct` holding itself through `opt` or `result` is rejected
  (both are held by value): make it a `gc struct Node { next: opt[Node] }`.
- Reference cycles are freed, including among objects tasks share and through
  a channel's queue. There are no weak references, and none are needed.
