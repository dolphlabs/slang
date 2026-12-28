/* What sl_strings.c gives the rest of the program: its types, macros and
 * prototypes. Read before sl_strings.c itself, and by every unit of a split --dev
 * build (emit_runtime_file, src/codegen/program.c). */
#ifndef SL_STRINGS_H
#define SL_STRINGS_H

SL_API long long sl_strings_find(const char *hay, const char *needle);
SL_API long long sl_strings_rfind(const char *hay, const char *needle);
SL_API bool sl_strings_contains(const char *hay, const char *needle);
SL_API bool sl_strings_has_prefix(const char *s, const char *p);
SL_API bool sl_strings_has_suffix(const char *s, const char *p);
SL_API long long sl_strings_count(const char *hay, const char *needle);
SL_API long long sl_strings_hash(const char *s);
SL_API char *sl_strings_trim_start(const char *s);
SL_API char *sl_strings_trim_end(const char *s);
SL_API char *sl_strings_trim(const char *s);
SL_API char *sl_strings_to_upper(const char *s);
SL_API char *sl_strings_to_lower(const char *s);
SL_API char *sl_strings_slice(const char *s, long long start, long long end);
SL_API char *sl_strings_repeat(const char *s, long long times);
SL_API char *sl_strings_replace(const char *s, const char *old,
    const char *neu);
SL_API sl_arr *sl_strings_split(const char *s, const char *sep);
SL_API char *sl_strings_join(sl_arr *parts, const char *sep);
SL_API char *sl_strings_from_bytes(sl_bytes *b, long long lo, long long hi);
SL_API char *sl_strings_from_bytes_lower(sl_bytes *b, long long lo,
    long long hi);
SL_API char *sl_strings_from_wire(sl_wire w, long long lo, long long hi);
SL_API char *sl_strings_from_wire_lower(sl_wire w, long long lo, long long hi);
SL_API long long sl_strings_find_field(sl_bytes *block, const char *name);
SL_API sl_bytes *sl_strings_join_bytes(sl_arr *parts, sl_bytes *sep);
SL_API sl_bytes *sl_strings_bytes_zero(long long n);
SL_API long long sl_strings_copy_into(sl_bytes *dst, long long at,
    sl_bytes *src, long long from, long long to);
SL_API char *sl_strings_from_float(double x);
SL_API char *sl_strings_escape_html(const char *s);
SL_API char *sl_strings_escape_js(const char *s);

#endif
