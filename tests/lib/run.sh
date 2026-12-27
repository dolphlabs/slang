#!/bin/sh
# Builds tests/lib/pricing as a shared and as a static library and runs
# programs in C, Python and Go that use it. A host whose toolchain is missing
# is skipped. Extra slangc flags go through as arguments (--asan, --race).
# Usage: tests/lib/run.sh [slangc flags]
cd "$(dirname "$0")/../.." || exit 1
d=$(mktemp -d "${TMPDIR:-/tmp}/sl_lib.XXXXXX")
trap 'rm -rf "$d"' EXIT
fail=0
CC=${CC:-cc}
case "$*" in
*--asan*) san="-fsanitize=address,undefined" ;;
*--race*) san="-fsanitize=thread -DDEEP=20000" ;;
*) san="" ;;
esac
case $(uname) in Darwin) so=dylib ;; *) so=so ;; esac

is_ok() { # name, command...
    name=$1; shift
    if out=$(timeout "${LIB_TIMEOUT:-120}" "$@" 2>&1) && [ "$out" = ok ]; then
        echo "PASS lib $name"
    else
        echo "FAIL lib $name:"; echo "$out" | head -40; fail=1
    fi
}
build() { # kind, slangc flags
    kind=$1; shift
    for l in pricing other; do
        ./slangc tests/lib/$l/$l.sl --lib "$kind" "$@" -o "$d/lib$l" > "$d/log" 2>&1 ||
            { echo "FAIL lib build $kind $l:"; cat "$d/log"; exit 1; }
        [ "$kind" = static ] && libs=$(sed -n 's/^link with://p' "$d/log")
    done
    return 0
}
command -v timeout > /dev/null || timeout() { shift; "$@"; }

build shared "$@"
$CC -g $san -I"$d" tests/lib/pricing/host.c -o "$d/host" -L"$d" -lpricing -lother \
    -Wl,-rpath,"$d" -lpthread || exit 1
is_ok "C shared" "$d/host"

# The collector of shared cycles in a library: it keeps up, and it ends when
# the library is stopped.
if ./slangc tests/lib/cycles/cycles.sl --lib shared "$@" -o "$d/libcycles" > "$d/log" 2>&1 &&
        $CC -g $san -I"$d" tests/lib/cycles/host.c -o "$d/cychost" -L"$d" -lcycles \
            -Wl,-rpath,"$d" -lpthread; then
    bound=bound
    [ -n "$san" ] && bound=
    is_ok "shared cycles" env SLANG_SHARED_CYCLES=1 "$d/cychost" $bound
else
    echo "FAIL lib build cycles:"; cat "$d/log"; fail=1
fi
if [ -z "$san" ]; then
    out=$({ "$d/host" abort; } 2>&1)
    case $out in
    *"price_abort panicked: "*"list index out of bounds"*) echo "PASS lib panic with no error to return" ;;
    *) echo "FAIL lib panic with no error to return: $out"; fail=1 ;;
    esac
    # only what the header declares is visible
    seen=$(nm -g "$d/libpricing.$so" | awk '$2 ~ /^[TDBRS]$/ {print $3}' | sed 's/^_//' |
        grep -v '^price_\|^pricing_' | tr '\n' ' ')
    if [ -z "$seen" ]; then echo "PASS lib hidden names"
    else echo "FAIL lib hidden names: $seen"; fail=1; fi
    if command -v python3 > /dev/null; then
        is_ok Python python3 tests/lib/pricing/host.py "$d/libpricing.$so"
    else echo "SKIP lib Python"; fi
    if command -v go > /dev/null; then
        cp tests/lib/pricing/gohost/main.go "$d/main.go"
        if CGO_CFLAGS="-I$d" CGO_LDFLAGS="-L$d -lpricing -Wl,-rpath,$d" \
            go build -o "$d/gohost" "$d/main.go"; then is_ok Go "$d/gohost"
        else fail=1; fi
    else echo "SKIP lib Go"; fi
    build static "$@"
    if $CC -g -I"$d" tests/lib/pricing/host.c -o "$d/hosts" "$d/libpricing.a" "$d/libother.a" $libs; then
        is_ok "C static" "$d/hosts"
    else fail=1; fi
    if command -v c++ > /dev/null; then
        printf '#include "pricing.h"\nint main() { return price_ok(true, 9) ? 0 : 1; }\n' > "$d/h.cc"
        if c++ "$d/h.cc" -I"$d" -o "$d/hcc" "$d/libpricing.a" $libs && "$d/hcc"; then echo "PASS lib C++"
        else echo "FAIL lib C++"; fail=1; fi
    fi
fi
if [ -z "$san" ]; then
    for t in tests/lib/fail_*; do
        if out=$(./slangc "$t/main.sl" --lib shared -o "$d/libbad" 2>&1); then
            echo "FAIL lib $(basename "$t") (compiled)"; fail=1
        elif printf '%s' "$out" | grep -qF "$(cat "$t/expected_error.txt")"; then
            echo "PASS lib $(basename "$t")"
        else
            echo "FAIL lib $(basename "$t"): $out"; fail=1
        fi
    done
fi
exit $fail
