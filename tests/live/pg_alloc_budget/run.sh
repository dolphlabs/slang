#!/usr/bin/env bash
# Allocation budget for a cached pg.pool_query (tests/live/pg_alloc_budget).
# Needs PG_URL. Fails when N queries make more than N * PER + SLACK heap
# allocations, or when they were not counted. Built with --mem-verify, which
# is what keeps the count.
set -euo pipefail
cd "$(dirname "$0")/../../.."
PER=33
SLACK=50
N=2000
bin=$(mktemp -d)/pg_alloc_budget
log=$(mktemp)
if ! ./slangc --mem-verify tests/live/pg_alloc_budget/main.sl -o "$bin" >"$log" 2>&1; then
    cat "$log"
    echo "FAIL pg.pool_query allocation budget: does not compile"
    exit 1
fi
# The program prints allocs=<blocks N queries allocated>.
if ! out=$(ALLOC_BUDGET_N=$N "$bin"); then
    echo "FAIL pg.pool_query allocation budget: $out"
    exit 1
fi
used=$(printf '%s\n' "$out" | sed -n 's/^allocs=\([0-9][0-9]*\)$/\1/p')
# A query cannot cost nothing: no count means nothing was measured. This
# check used to read a missing count as 0, and passed.
if [ -z "$used" ] || [ "$used" -lt "$N" ]; then
    echo "FAIL pg.pool_query allocation budget: no allocation count (got: $out)"
    exit 1
fi
limit=$((N * PER + SLACK))
per=$(awk -v u="$used" -v n="$N" 'BEGIN{printf "%.1f", u / n}')
if [ "$used" -gt "$limit" ]; then
    echo "FAIL pg.pool_query allocation budget: $per per query (budget $PER)"
    exit 1
fi
echo "PASS pg.pool_query allocation budget: $per per query (budget $PER)"
