#!/bin/sh
# Every function and variable the runtime exports (SL_API and friends in
# runtime/*.c) must be declared in a runtime header. The units of a --dev
# build see only the headers, so a missing one breaks just the programs that
# use it, and only under --dev.
#
#   tests/headers.sh [runtime-dir]
set -u
rt=${1:-runtime}
# The exported names in the given files: the word before the first "(", or
# for a variable the last word before "=", ";" or "[".
exported() {
    cat "$@" | awk '
        !on && /^(SL_NO_TSAN )?SL_API(_INLINE|_ALWAYS_INLINE|_DECL)? / { on = 1; t = "" }
        on {
            t = t " " $0
            if (!match($0, /[={;]/)) next
            on = 0
            gsub(/__attribute__ *\(\([^)]*\([^)]*\)[^)]*\)\)|__attribute__ *\(\([^)]*\)\)/, "", t)
            sub(/[={;[].*/, "", t)
            sub(/\(.*/, "", t)
            sub(/ +$/, "", t)
            sub(/.*[ *]/, "", t)
            print t
        }' | sort -u
}
work=$(mktemp -d "${TMPDIR:-/tmp}/slang_headers.XXXXXX")
trap 'rm -rf "$work"' EXIT
exported "$rt"/*.c >"$work/defined"
exported "$rt"/*.h >"$work/declared"
n=$(wc -l <"$work/defined" | tr -d ' ')
missing=$(comm -23 "$work/defined" "$work/declared")
if [ -n "$missing" ] || [ "$n" -lt 500 ]; then
    echo "FAIL runtime headers: exported by runtime/*.c ($n names), declared in no header:"
    echo "$missing" | sed 's/^/  /'
    exit 1
fi
echo "PASS runtime headers ($n exported names, all declared)"
