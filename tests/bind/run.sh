#!/bin/sh
# slangc bind: what it writes for a header with a bit of everything, a program
# that uses what it writes, and that the check behind 'include' accepts it for
# system headers, which nobody wrote with slang in mind.
cd "$(dirname "$0")/../.." || exit 1
d=$(mktemp -d "${TMPDIR:-/tmp}/sl_bind.XXXXXX")
trap 'rm -rf "$d"' EXIT
fail=0
slangc=$PWD/slangc

cp tests/bind/odd.h "$d/"
if (cd "$d" && "$slangc" bind ./odd.h) > "$d/odd.sl" 2>"$d/log" &&
    diff tests/bind/expected.sl "$d/odd.sl" > "$d/diff"; then
    echo "PASS bind odd.h"
else
    echo "FAIL bind odd.h"; head -20 "$d/log" "$d/diff"; fail=1
fi

mkdir "$d/use" "$d/use/shapes"
cp tests/ffi_include/shapes.[ch] "$d/use/shapes/"
cat > "$d/use/main.sl" <<'X'
import "shapes";
import "c";
let s: shapes.Shape = c.zero();
shapes.shape_set(&mut s, "box", shapes.BLUE as u32, true);
println(c.str(&mut s.name) ?? "none");
println(s.color);
println(shapes.point_len(shapes.Point { x: 3.0, y: 4.0 }));
println(shapes.SHAPE_NAME);
X
if (cd "$d/use/shapes" && "$slangc" bind ./shapes.h -o shapes.sl --link ./shapes.c --link m) 2>"$d/log" &&
    out=$(./slangc "$d/use/main.sl" --run 2>>"$d/log") &&
    [ "$out" = "$(printf 'box\n6\n5\n8')" ]; then
    echo "PASS bind a package"
else
    echo "FAIL bind a package: $out"; head -20 "$d/log"; fail=1
fi

for h in stdio.h stdlib.h string.h math.h time.h sys/stat.h signal.h netdb.h \
    pthread.h sqlite3.h; do
    n=$(echo "$h" | tr -c 'a-z0-9\n' _)
    mkdir "$d/$n"
    if ./slangc bind "$h" -o "$d/$n/main.sl" > "$d/log" 2>&1 &&
        [ "$(grep -c '^pub extern fn' "$d/$n/main.sl")" -gt 3 ] &&
        echo 'println(1);' >> "$d/$n/main.sl" &&
        ./slangc "$d/$n/main.sl" --emit-c -o "$d/$n/x" > "$d/log" 2>&1; then
        echo "PASS bind $h"
    else
        echo "FAIL bind $h"; head -10 "$d/log"; fail=1
    fi
done
exit $fail
