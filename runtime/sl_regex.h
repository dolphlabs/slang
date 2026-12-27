/* What sl_regex.c gives the rest of the program: its types, macros and
 * prototypes. Read before sl_regex.c itself, and by every unit of a split --dev
 * build (emit_runtime_file, src/codegen/program.c). */
#ifndef SL_REGEX_H
#define SL_REGEX_H

SL_API bool sl_regex_is_match(void *rev, const char *s);
SL_API bool sl_regex_is_match_bytes(void *rev, sl_bytes *b);
SL_API sl_arr *sl_regex_find(void *rev, const char *s);
SL_API sl_arr *sl_regex_find_at(void *rev, const char *s, long long from);
SL_API sl_arr *sl_regex_find_bytes(void *rev, sl_bytes *b);
SL_API sl_arr *sl_regex_find_bytes_at(void *rev, sl_bytes *b, long long from);
SL_API long long sl_regex_groups(void *rev);
SL_API void sl_regex_free(void *rev);
SL_API sl_res_rawptr_str *sl_regex_compile(const char *pat);

#endif
