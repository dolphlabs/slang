# slang

> A statically typed language built primarily for server-side and network programming. Compiles to C.

slang is a statically typed language built primarily for server-side and network programming -- that is the focus, not a limit. It compiles to C, schedules M:N green threads, manages memory by reference counting with no collector pauses, and ships its standard library inside the compiler.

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

---

slang is built and maintained by **Dolphlabs** (Dolph Tech Limited) — https://dolphlabs.com
