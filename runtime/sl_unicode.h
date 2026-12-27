/* What sl_unicode.c gives the rest of the program: its types, macros and
 * prototypes. Read before sl_unicode.c itself, and by every unit of a split --dev
 * build (emit_runtime_file, src/codegen/program.c). */
#ifndef SL_UNICODE_H
#define SL_UNICODE_H

SL_API bool sl_unicode_valid(const char *s);
SL_API bool sl_unicode_valid_bytes(sl_bytes *b);
SL_API long long sl_unicode_count(const char *s);
SL_API sl_arr *sl_unicode_runes(const char *s);
SL_API sl_opt_str *sl_unicode_encode(long long cp);
SL_API const char *sl_unicode_truncate(const char *s, long long n);
SL_API const char *sl_unicode_fold(const char *s);
SL_API const char *sl_unicode_nfd(const char *s);
SL_API const char *sl_unicode_nfc(const char *s);
SL_API bool sl_unicode_is_nfc(const char *s);
SL_API bool sl_unicode_equal_fold(const char *x, const char *y);

#endif
