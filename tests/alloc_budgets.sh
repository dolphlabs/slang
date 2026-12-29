#!/bin/sh
# Allocation budgets: heap allocations per operation, pinned for paths where
# the count is the point. Run by tests/run_tests.sh; alone, from the repo
# root:
#
#   sh tests/alloc_budgets.sh        BUDGET_TESTS="name:n:per:slack ..." to
#                                    run other ones
#
# Each program has an ALLOC_BUDGET_N mode that repeats one operation N times
# and nothing else, so its count at N minus its count at 0 is N operations'
# worth, which must not exceed N * per + slack. The count is
# SLANG_MEM_STAT's, which only a --mem-verify build has: blocks from the heap
# and from task arenas. No count is a failure, not a zero.
#
# Going over is a regression to explain, not a number to re-pin; coming in
# under means the budget should come down with it.
#   http_read_wire       http.read + wants_close on a pipelined GET. Was
#                        20 (every ok()/err() and struct the parse threaded
#                        through, an opt per close check), then 7, then 6;
#                        5 now. The slack is for requests cut off at the end
#                        of the buffer: each such parse attempt makes a
#                        WireHead too (about 13 in 2000 here), and how often
#                        that happens depends on how the kernel splits the
#                        recvs.
#   bytes_empty_literal  b"" stored into a gc struct field. Was 2; a shared
#                        static now.
#   json_decode_budget   json.decode of a 20-item body into structs. Was 278
#                        (a parse-tree node per value, a copy of every
#                        number, a string per key); 46 now, the values the
#                        decode returns.
#   http_write_extra_budget  http.write of a JSON response with a request
#                        id and three security headers. With the id alone
#                        it was 52: the general emit rebuilt and lowercased
#                        every header name per line in each of its two
#                        passes; then 2: the line's bytes, once per pass.
#                        A line that cannot be content-length, connection,
#                        content-type or location is written uncopied:
#                        first by its first letter (0 for the id), now
#                        also by where its colon is (0, not 4, with
#                        content-security-policy and cache-control).
#   builder_bytes_lazy   builder.new_bytes, one long write, take. Was 8 (a
#                        512-byte chunk built as a str then copied to
#                        bytes before any write, and take always joining);
#                        5 now: the builder, its piece list, the piece,
#                        the reset's new list and its growth.
#   redis_read_budget    one redis PING round trip, client and in-process
#                        server together. Was 72, with the bytes copied per
#                        reply growing toward 1MB (the client appended every
#                        recv to its whole buffer); 36 now and flat. The
#                        slack covers a reply split across two recvs.
#   map_new_budget       a map of one entry. Was 6 (the map and five buffers);
#                        2 now, with the buffers in one block.
#   concat_chain         "[" + a + "] " + b + " #" + to_str(n). Was 6, a str
#                        per +; 2 now, the to_str and the result.
#   strings_unchanged    to_lower, trim, trim_end and trim_start of a str with
#                        nothing to change. Was 4, a copy each; 0 now.
set -u

specs=${BUDGET_TESTS:-"
    http_read_wire:2000:5:40 bytes_empty_literal:100000:0:0
    json_decode_budget:1000:46:0 http_write_extra_budget:10000:0:0
    builder_bytes_lazy:10000:5:0 redis_read_budget:1000:36:20
    map_new_budget:10000:2:0
    concat_chain:10000:2:0 strings_unchanged:10000:0:0
"}
work=$(mktemp -d "${TMPDIR:-/tmp}/slang_budgets.XXXXXX")
trap 'rm -rf "$work"' EXIT
fail=0

# heap + arena blocks the program allocated with ALLOC_BUDGET_N=$2; nothing
# if it failed or printed no count
count() {
    SLANG_MEM_STAT=1 ALLOC_BUDGET_N=$2 "$1" 2>"$work/err" >"$work/out" ||
        return 0
    sed -n 's/^slang-mem-stat allocs=\([0-9]*\) .* arena_allocs=\([0-9]*\).*$/\1 \2/p' \
        "$work/err" | awk '{ print $1 + $2 }'
}

for spec in $specs; do
    IFS=: read -r name n per slack <<EOF
$spec
EOF
    bin="$work/$name"
    if ! ./slangc --mem-verify "tests/$name/main.sl" -o "$bin" >"$work/log" 2>&1; then
        echo "FAIL allocation budget $name (compile)"
        tail -5 "$work/log"
        fail=1
        continue
    fi
    a0=$(count "$bin" 0)
    an=$(count "$bin" "$n")
    # every program allocates something before its loop
    if [ -z "$a0" ] || [ -z "$an" ] || [ "$a0" -eq 0 ]; then
        echo "FAIL allocation budget $name (no count; it printed: $(cat "$work/out" "$work/err" | head -c 200 | tr '\n' ' '))"
        fail=1
    elif [ $((an - a0)) -gt $((n * per + slack)) ]; then
        echo "FAIL allocation budget $name: $((an - a0)) allocations for" \
             "$n operations, budget $per per operation + $slack"
        fail=1
    else
        echo "PASS allocation budget $name ($((an - a0)) for $n, budget $per each + $slack)"
    fi
done
exit $fail
