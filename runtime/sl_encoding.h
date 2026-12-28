/* What sl_encoding.c gives the rest of the program: its types, macros and
 * prototypes. Read before sl_encoding.c itself, and by every unit of a split --dev
 * build (emit_runtime_file, src/codegen/program.c). */
#ifndef SL_ENCODING_H
#define SL_ENCODING_H

SL_API sl_bytes *sl_encoding_float64_to_le(double value);
SL_API sl_res_float_str *sl_encoding_float64_from_le(sl_bytes *bytes);
SL_API char *sl_encoding_hex_encode(sl_bytes *b);
SL_API sl_res_bytes_str *sl_encoding_hex_decode(const char *s);
SL_API char *sl_encoding_base64_encode(sl_bytes *b);
SL_API sl_res_bytes_str *sl_encoding_base64_decode(const char *s);
SL_API char *sl_encoding_base64url_encode(sl_bytes *b);
SL_API sl_res_bytes_str *sl_encoding_base64url_decode(const char *s);
SL_API char *sl_encoding_url_encode(const char *s);
SL_API sl_res_str_str *sl_encoding_url_decode(const char *s);
SL_API char *sl_encoding_form_encode(const char *s);
SL_API sl_res_str_str *sl_encoding_form_decode(const char *s);
SL_API sl_opt_str *sl_encoding_query_get(const char *url, const char *key);
SL_API sl_arr *sl_encoding_query_keys(const char *url);
SL_API sl_res__int__str *sl_encoding_json_tape(const char *text);
SL_API sl_bytes *sl_encoding_xor_mask(sl_bytes *head, sl_bytes *data,
    sl_bytes *key);
SL_API char *sl_encoding_base32_encode(sl_bytes *b);
SL_API sl_res_bytes_str *sl_encoding_base32_decode(const char *s);
SL_API char *sl_encoding_base32hex_encode(sl_bytes *b);
SL_API sl_res_bytes_str *sl_encoding_base32hex_decode(const char *s);
SL_API char *sl_encoding_crockford_encode(sl_bytes *b);
SL_API sl_res_bytes_str *sl_encoding_crockford_decode(const char *s);
SL_API sl_arr *sl_encoding_csv_record(sl_bytes *data, long long from,
    long long sep, long long quote, long long flags);

#endif
