/* Signatures for the 'strings' package -- see native.c's
 * native_check/native_gen for the table-driven dispatch these plug
 * into, and internal.h for the NatSig/NatArgKind types.
 *
 * Why this is native rather than a slang source package: `str` supports
 * len, +, == and nothing else -- it cannot be indexed or sliced -- so
 * none of this can be written in slang without converting to `bytes`
 * and back on every call. byteutil already covers the bytes side; this
 * covers `str` directly, with no round trip.
 *
 * Everything here is pure libc, so unlike crypto and sql the `strings`
 * import adds no link flag.
 *
 * Indices are BYTE offsets, and the ASCII case operations only touch
 * A-Z / a-z. slang's `str` is UTF-8 bytes (see the README's Types
 * table); pretending otherwise would mean shipping a Unicode table and
 * a normalisation policy, which is a different project. Callers working
 * in other scripts should treat these as byte operations, because that
 * is what they are. */

#include "../internal.h"

const NatSig STRINGS_SIGS[] = {
    /* search. find returns a byte offset, or -1 -- the same convention
       byteutil.find uses, so the two read alike. */
    {"strings", "find", 2, {NA_STR, NA_STR}, "int", 0},
    {"strings", "rfind", 2, {NA_STR, NA_STR}, "int", 0},
    {"strings", "contains", 2, {NA_STR, NA_STR}, "bool", 0},
    {"strings", "has_prefix", 2, {NA_STR, NA_STR}, "bool", 0},
    {"strings", "has_suffix", 2, {NA_STR, NA_STR}, "bool", 0},
    {"strings", "count", 2, {NA_STR, NA_STR}, "int", 0},
    /* a fast 64-bit hash, never negative, for sharding and hash
       tables inside one process: not stable across platforms or
       slang versions, so never store or send it. */
    {"strings", "hash", 1, {NA_STR}, "int", 0},

    /* trimming. trim removes ASCII space, tab, CR and LF -- the set
       that shows up at the ends of header lines and config values. */
    {"strings", "trim", 1, {NA_STR}, "str", 0},
    {"strings", "trim_start", 1, {NA_STR}, "str", 0},
    {"strings", "trim_end", 1, {NA_STR}, "str", 0},

    /* case: ASCII only, deliberately. See the header comment. */
    {"strings", "to_upper", 1, {NA_STR}, "str", 0},
    {"strings", "to_lower", 1, {NA_STR}, "str", 0},

    /* shaping */
    {"strings", "slice", 3, {NA_STR, NA_I64, NA_I64}, "str", 0},
    {"strings", "repeat", 2, {NA_STR, NA_I64}, "str", 0},
    {"strings", "replace", 3, {NA_STR, NA_STR, NA_STR}, "str", 0},

    /* split/join are inverses and belong together: splitting a config
       value and putting it back together is one round trip, not two
       unrelated operations. */
    {"strings", "split", 2, {NA_STR, NA_STR}, "[str]", 0},
    {"strings", "join", 2, {NA_ARR_STR, NA_STR}, "str", 0},
    /* The bytes counterpart. Concatenating bytes with `+` copies both
       sides, so assembling n pieces that way costs O(n^2); this sizes
       the result once and copies each piece once. */
    {"strings", "join_bytes", 2, {NA_ARR_BYTES, NA_BYTES}, "bytes", 0},

    /* Zeroed bytes of exactly n bytes, in one allocation instead of
       two: sizing a response via strings.repeat (a str) + to_bytes
       (a copy) costs a throwaway str of the same size on every call.
       Negative counts read as 0, the same clamp strings.repeat uses,
       so a caller cannot request a negative allocation. */
    {"strings", "bytes_zero", 1, {NA_INT}, "bytes", 0},

    /* copy_into(dst, at, src, from, to): src[from..to] over dst from at,
       in place, returning at + (to - from). One memmove where a slang
       loop pays two bounds checks and a preemption poll per byte -- the inner
       loop of every codec and buffer writer. Copies forward, so an
       overlapping range earlier in the same buffer repeats (an LZ77
       match). A range outside either buffer stops the program, as an
       index outside it does. */
    {"strings", "copy_into", 5, {NA_BYTES, NA_INT, NA_BYTES, NA_INT, NA_INT}, "int", 0},

    /* `to_str(b[lo..hi])` is two allocations and two copies: the slice,
       then the str made from it. A parser pulling a field out of a buffer
       does that for every field of every message -- http's header values,
       method, path and version are all this shape. Sizing the str once
       and copying the range straight into it halves both. */
    {"strings", "from_bytes", 3, {NA_BYTES, NA_INT, NA_INT}, "str", 0},

    /* The same, lowercasing ASCII as it copies. A header name is wanted
       lowercased and nothing else, and doing it here costs one pass over
       bytes already being copied -- where `lower_ascii(to_str(b[lo..hi]))`
       cost four allocations and three passes. */
    {"strings", "from_bytes_lower", 3, {NA_BYTES, NA_INT, NA_INT}, "str", 0},

    /* The wire-range counterparts: one allocation for a str straight out
       of an arena buffer, where to_str(w[lo..hi]) costs the slice view
       plus the str. http's head fields (method, path, version, header
       names/values) are all this shape when the buffer stays a wire. */
    {"strings", "from_wire", 3, {NA_WIRE, NA_INT, NA_INT}, "str", 0},

    /* from_wire, lowercasing ASCII during the copy. */
    {"strings", "from_wire_lower", 3, {NA_WIRE, NA_INT, NA_INT}, "str", 0},

    /* Case-insensitive last-match search for one HTTP header's value
       inside an already-framed header block: CRLF-separated "name:
       value" lines. Returns the offset just past the matching line's
       colon (before OWS trimming), or -1. A native rather than a slang
       loop specifically because the caller's own `name: str` is compared
       directly, with no to_bytes(name) to pay for first -- that
       conversion alone would cost more than the whole point of not
       building a map. */
    {"strings", "find_field", 2, {NA_BYTES, NA_STR}, "int", 0},

    /* the shortest text that parses back to exactly this float.
       to_str uses %g, six significant digits, which is right for
       printing and wrong for anything that must round-trip. */
    {"strings", "from_float", 1, {NA_F64}, "str", 0},

    /* escaping, for text built by hand and for stdlib/template, which
       escapes every action through these. Each returns its input
       unchanged -- no allocation -- when nothing needs escaping.
       escape_html: & < > " ' as character references, safe in text and
       in a quoted attribute value of either quote. escape_js: the inside
       of a JavaScript string literal of any quote, safe inside <script>
       and inside an attribute (quotes, ` $ < > &, controls and
       U+2028/U+2029 become escapes). */
    {"strings", "escape_html", 1, {NA_STR}, "str", 0},
    {"strings", "escape_js", 1, {NA_STR}, "str", 0},
};

const int STRINGS_SIGS_LEN = sizeof(STRINGS_SIGS) / sizeof(STRINGS_SIGS[0]);
