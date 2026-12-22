#!/bin/sh
# The package cost claims in README.md, measured on this host: slang
# against Go (and Python, PCRE2, POSIX regex where the claim names them)
# on the same generated inputs. Prints every run; README quotes medians.
#
#   bench/pkg/run.sh            needs slangc built at the repo root, go,
#                               python3, and pcre2 for the regex C side
set -eu
cd "$(dirname "$0")"
SLANGC=${SLANGC:-../../slangc}
OUT=${TMPDIR:-/tmp}/slang-pkg-bench
mkdir -p "$OUT"
python3 gen.py data
for d in xml csv toml yaml regex regex_par regex_rss vec bigint tmpl concat bomb; do
    "$SLANGC" "$d/main.sl" -o "$OUT/$d" >/dev/null
done
for d in xml csv toml yaml tmpl; do (cd "$d/go" && go build -o "$OUT/$d.go" .); done
cc -O2 regex/c.c -o "$OUT/regex.c" $(pcre2-config --cflags --libs8)
echo "== host"; uname -a
for d in xml csv toml yaml tmpl; do echo "== $d"; "$OUT/$d"; "$OUT/$d.go"; done
python3 xml/py.py; python3 toml/py.py
echo "== regex"; "$OUT/regex"; "$OUT/regex.c"; "$OUT/regex_par"
"$OUT/regex_rss"; MODE=sql "$OUT/regex_rss"; TASKS=6000 "$OUT/regex_rss"
echo "== vec"; "$OUT/vec"
echo "== bigint"; "$OUT/bigint"
echo "== builder"; "$OUT/concat"
echo "== gunzip bomb"; "$OUT/bomb"
