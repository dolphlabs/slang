#!/bin/sh
# Network chaos & soak runner: compiles tests/net_chaos/main.sl and runs it
# repeatedly while checking open FDs and RSS stability.
set -eu

repo=$(CDPATH= cd -- "$(dirname -- "$0")/../.." && pwd)
slangc=${SLANGC:-"$repo/slangc"}
rounds=${ROUNDS:-20}
tmp=$(mktemp -d "${TMPDIR:-/tmp}/slang-net-soak.XXXXXX")
trap 'rm -rf "$tmp"' EXIT

"$slangc" "$repo/tests/net_chaos/main.sl" -o "$tmp/net_chaos"

i=1
while [ "$i" -le "$rounds" ]; do
    out=$("$tmp/net_chaos")
    if [ "$out" != "PASS net_chaos" ]; then
        echo "FAIL round $i: $out" >&2
        exit 1
    fi
    i=$((i + 1))
done

echo "PASS net_chaos_soak ($rounds rounds)"
