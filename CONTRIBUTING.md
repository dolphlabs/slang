# Contributing to slang

Thank you for wanting to help. This file is what you need to build the
compiler, run its tests, and get a change merged.

By contributing you agree that your contribution is licensed under the
[MIT licence](LICENSE), like the rest of the project. Please sign your commits
off (`git commit -s`), which adds a `Signed-off-by:` line certifying the
[Developer Certificate of Origin](https://developercertificate.org/). Nothing
checks this automatically yet; we ask that you do it anyway.

Everyone taking part is expected to follow the [Code of
Conduct](CODE_OF_CONDUCT.md). To report a security problem, read
[SECURITY.md](SECURITY.md) and do not open a public issue.

## Build and test

You need a C compiler and `make`. Some packages need system libraries:

| Needed for | Library |
|---|---|
| `net` over TLS, `crypto` | OpenSSL |
| `httpc` | OpenSSL, zlib, zstd, Brotli |
| `compress` | zlib, zstd, Brotli, lz4 |
| `sql` | SQLite |

On Debian or Ubuntu:

```sh
sudo apt install git python3 build-essential libssl-dev libsqlite3-dev \
    zlib1g-dev libzstd-dev libbrotli-dev liblz4-dev
```

On macOS, run `brew install openssl zstd brotli lz4`; the Xcode command-line
tools provide the rest. `python3` is used by a few tests and by the docs
build.

```sh
make            # build ./slangc against this working tree
make test       # the whole suite
make docs       # rebuild the documentation site
```

**Run one `make test` at a time.** Every run writes `main.gen.c` in the
working directory, so two at once corrupt each other and produce failures that
are not real.

A test that fails on its own can be run directly:

```sh
./slangc tests/<name>/main.sl --run
```

## What a change needs

- **A test.** A positive test is `tests/<name>/main.sl` with an
  `expected.txt` of its exact output (and a `stdin.txt` if it reads input). A
  test that must be *rejected* is `tests/fail_<name>/main.sl`, and it must fail
  to compile. Each directory is one package, so a test that needs several
  programs gets a subdirectory each (see `tests/io_tty`).
- **For a bug fix, a test that fails without the fix.** Show it: run the test
  against the code before your change and say what it printed. A regression
  test that passes on the broken code proves nothing.
- **Memory-safety changes get the leak and sanitizer runs.** The test must
  pass `tests/leaks.sh`, which runs every test under `--mem-verify` and fails
  on any block still live at exit. If it shares values between tasks, also add
  it to the lists in `tests/sanitize.sh` (AddressSanitizer: a use-after-free or
  double free) and `tests/race.sh` (ThreadSanitizer, Linux only).
- **Generated C stays warning-free.** `make test` checks it, under the
  platform's own compiler.
- **Docs.** The README is the source of the documentation site. After changing
  the README, a `pub` declaration in `stdlib/`, a native package's signature
  table, or `bench/RESULTS.md`, run `make docs` and commit the result: `docs/`
  is tracked. If two branches conflict in `docs/`, regenerate it; do not merge
  it by hand.

Changes to the runtime, the scheduler, `net` or memory management should be run on
Linux as well as macOS. Continuous integration runs on merges to `main` and on
manual dispatch, which runs the workflow on any branch, native linux-arm64
included: `gh workflow run ci.yml --ref <branch>` (on a fork, in your own
Actions). Without that, run the suite yourself, for instance in an Ubuntu
24.04 container built from `git ls-files` (a macOS-built `slangc` or
`tests/runtime/test_rc` copied into it will not run).

## Workflow

- Work is integrated on `main`, and releases are tagged from it.
- **Branch each change from the current `main`, one branch per task, and open the
  pull request against `main`.** Do not build a branch on top of another
  unmerged one: if the first changes, the second is stranded.
- Write the pull request description for someone who has not seen the
  conversation: what changed and why, the evidence (what failed before, what
  passes now), where you ran the suite, and anything you did not do.

## Releasing

A pushed version tag is the release; `.github/workflows/release.yml` does
the rest.

1. On a branch from `main`, bump `VERSION` in the `Makefile` and
   `SLANG_VERSION` in `src/main.c`, and merge it into `main`.
2. Tag `main` with an annotated tag. Its first line is the release title
   and the rest is the release notes: what changed, for a user.

   ```sh
   git tag -a v0.2.2 -m "slang v0.2.2" -m "<what changed>" origin/main
   git push origin v0.2.2
   ```

The workflow refuses a lightweight tag, a tag not on `main`, or a version
that does not match the tag. It runs the full suite on Linux x86_64 and
arm64, builds a tarball on each, installs it outside the source tree and
builds a new project with it, and only then publishes the release with the
tarballs and a `SHA256SUMS`. macOS is switched off in this workflow and in
CI, because GitHub's macOS runners were not picking up jobs, so run
`make test` on a Mac before you tag. If any
platform fails, nothing is published: fix it, delete and re-push the tag,
or re-run the workflow.

`gh workflow run release.yml -f tag=vX.Y.Z` releases a tag that already
exists. It makes a draft by default, which only maintainers can see, so a
change to the workflow can be tried without publishing; `-f draft=false`
publishes. Re-running for the same tag replaces the tarballs and notes,
and never turns a published release back into a draft.

## If you touch `runtime/`

The runtime is C that `slangc` splices into every program it compiles, and it
runs on green threads with unusual constraints. Get these wrong and the failure
is rare and hard to reproduce.

- **Exported functions are declared in the file's header** (`sl_net.c`,
  `sl_net.h`): types, macros and `SL_API` prototypes go there. A `--dev` build's
  units see only the headers; `tests/headers.sh` checks none is missing.
- **Task stacks move when they grow** (at a checkpoint, or on a fault in the
  guard page). C code with no checkpoint gets only what is left:
  no large stack arrays and no deep recursion. Never keep a pointer into a
  task's stack where the grower cannot see it; `AGENTS.md` §6 has the rule.
- **Bracket every libc call** that can allocate or take a lock (`malloc`,
  `free`, `stdio`, `getaddrinfo`, and so on) with `sl_rt_preempt_disable()` and
  `sl_rt_preempt_enable()`. A task can be preempted asynchronously between any
  two instructions.
- **Never take a checkpoint while holding a mutex.** `sl_rt_checkpoint()` can
  yield or move the stack, which switches the task out with the lock held.
- **Every reference has one owner that drops it.** A store into a heap object
  retains what it stores and releases what it overwrites. A missing release is
  a leak; a missing retain is a use-after-free.
- The runtime files are joined into **one translation unit**, so their order
  matters (`sl_net.c` comes before `sl_io.c`, which uses its reactor).
- **Never read a `_Thread_local` bare from code that can run on a task.** A
  task moves between OS threads at every park, yield and preemption, and the
  C compiler keeps a thread-local's address across those calls (GCC on
  aarch64 caches the thread pointer; clang on Darwin, the TLV address), so a
  bare read uses another worker's state. That holds even inside a preemption
  bracket: the bracket stops the task moving, not the compiler reusing an
  address computed before it. Read the current task with `SL_RT_TLS_CUR()`
  inside a bracket or `sl_rt_cur()` outside one, and any other thread-local
  through its `SL_RT_TLS_ADDR_FN` accessor inside a bracket (see that macro in
  `runtime/sl_core.c`). Bare reads are for code that only runs on a thread's
  own stack: the worker loop, `sl_worker_after_switch`, signal handlers.

The README's *How it works* and *Memory management* sections explain why.

## If you change the language

slang is meant to be cheap to learn and to write, for a person and for an
LLM agent alike, and the second is measurable (the agent benchmark in
next-steps §13). An agent has never seen slang in training, so every
construct it cannot guess costs it tokens: a failed compile, an error to
read, another attempt. Four rules follow, and a change that breaks one
needs a discussion before code.

- **Familiar syntax.** slang reads like Go and Swift (`fn`, `let`,
  `guard let`, `chan`, `??`, `switch` with `case`) because models and
  people already know those forms. A new construct takes the form the
  nearest mainstream language gives it. Novel syntax needs evidence that
  the familiar form cannot work here, such as the retries it causes
  agents, not a preference.
- **Errors say the fix.** A new diagnostic names the construct and what to
  write instead (`annotate it, e.g. let xs: [int] = []`), and goes
  through `cg_error`, the one place that decides how an error looks. A
  compiler error must never reach the user as the C compiler's own output.
- **Deliberately absent.** No closures, exceptions, null, interfaces or
  reflection. Each was left out for a reason the README gives (function
  values name code, never the heap; errors are values; absence is `opt`).
  Do not add them or emulate them.
- **The one-page guide stays true.** A change to what a program can write
  updates `www/llms-small.md`, whose examples the suite compiles and runs,
  and the README section it belongs to.
