/* What sl_json.c gives the rest of the program: its types, macros and
 * prototypes. Read before sl_json.c itself, and by every unit of a split --dev
 * build (emit_runtime_file, src/codegen/program.c). */
#ifndef SL_JSON_H
#define SL_JSON_H

typedef enum { SL_JV_NULL, SL_JV_BOOL, SL_JV_NUM, SL_JV_STR, SL_JV_ARR, SL_JV_OBJ } sl_jv_kind;
typedef struct sl_json_val sl_json_val;
struct sl_json_val {
    sl_jv_kind kind;
    union {
        bool b;
        /* The literal as written, next to its double: the double is
         * exact only up to 2^53, so integers decode from the text (see
         * sl_json_num_int). Fits the union without growing it. */
        struct { double d; char *text; } num;
        char *str;
        struct { sl_json_val **items; long long len; } arr;
        struct { char **keys; sl_json_val **vals; long long len; } obj;
    } as;
};

#define SL_JSON_MAX_DEPTH 512

typedef struct {
    const char *s;
    long long len;
    long long pos;
    long long depth;
    char *err;
    char *key;   /* the last escaped key sl_jd_key decoded; see sl_jd_done */
} sl_jparser;

SL_API char *sl_jparse_string_raw(sl_jparser *p);
SL_API void sl_json_tree_free(sl_json_val *root);
SL_API sl_json_val *sl_json_parse(const char *s, long long len, char **errmsg);
SL_API sl_json_val *sl_json_obj_get(sl_json_val *v, const char *key);
SL_API const char *sl_json_kind_name(sl_json_val *v);
SL_API char *sl_json_errf(const char *fmt, ...);
SL_API char *sl_json_wrap_err(const char *ctx, char *inner);
SL_API bool sl_json_dec_num(sl_json_val *v, double *out, char **err);
SL_API bool sl_json_dec_bool(sl_json_val *v, bool *out, char **err);
SL_API bool sl_json_dec_str(sl_json_val *v, const char **out, char **err);
SL_API bool sl_json_dec_time(sl_json_val *v, long long *sec, long long *nsec,
    char **err);

typedef struct {
    long long l[5];
    long long scale;
    bool neg;
} sl_jdec;

SL_API bool sl_json_dec_decimal(sl_json_val *v, sl_jdec *out, char **err);
SL_API bool sl_json_dec_bytes(sl_json_val *v, sl_bytes **out, char **err);

SL_API_DECL bool sl_json_dec_i8(sl_json_val *v, int8_t *out, char **err);
SL_API_DECL bool sl_json_dec_i16(sl_json_val *v, int16_t *out, char **err);
SL_API_DECL bool sl_json_dec_i32(sl_json_val *v, int32_t *out, char **err);
SL_API_DECL bool sl_json_dec_u8(sl_json_val *v, uint8_t *out, char **err);
SL_API_DECL bool sl_json_dec_u16(sl_json_val *v, uint16_t *out, char **err);
SL_API_DECL bool sl_json_dec_u32(sl_json_val *v, uint32_t *out, char **err);
SL_API_DECL bool sl_json_dec_i64(sl_json_val *v, int64_t *out, char **err);
SL_API_DECL bool sl_json_dec_u64(sl_json_val *v, uint64_t *out, char **err);
SL_API_DECL bool sl_json_dec_int(sl_json_val *v, long long *out, char **err);

SL_API bool sl_json_dec_f32(sl_json_val *v, float *out, char **err);
SL_API bool sl_json_dec_f64(sl_json_val *v, double *out, char **err);
SL_API int sl_jd_peek(sl_jparser *p);
SL_API bool sl_jd_eat(sl_jparser *p, int c);
SL_API bool sl_jd_open(sl_jparser *p, int c);
SL_API bool sl_jd_empty(sl_jparser *p, int close);
SL_API bool sl_jd_more(sl_jparser *p, int close, bool *done);
SL_API __attribute__((noinline)) bool sl_jd_skip(sl_jparser *p);
SL_API bool sl_jd_key(sl_jparser *p, const char **k, long long *klen);
SL_API void sl_jd_done(sl_jparser *p);
SL_API_ALWAYS_INLINE int sl_jbytes_eq(const char *a, const char *b,
    long long n);
SL_API_ALWAYS_INLINE int sl_jd_key_is(sl_jparser *p, const char *q,
    long long qn);
SL_API bool sl_jd_end(sl_jparser *p);
SL_API void sl_json_stack_for(const char *s, long long n, size_t per_level);
SL_API bool sl_jd_null(sl_jparser *p);
SL_API bool sl_jd_bool(sl_jparser *p, bool *out);
SL_API bool sl_jd_str(sl_jparser *p, const char **out);
SL_API bool sl_jd_bytes(sl_jparser *p, sl_bytes **out);
SL_API bool sl_jd_time(sl_jparser *p, long long *sec, long long *nsec);
SL_API bool sl_jd_decimal(sl_jparser *p, sl_jdec *out);

SL_API_DECL bool sl_jd_i8(sl_jparser *p, int8_t *out);
SL_API_DECL bool sl_jd_i16(sl_jparser *p, int16_t *out);
SL_API_DECL bool sl_jd_i32(sl_jparser *p, int32_t *out);
SL_API_DECL bool sl_jd_u8(sl_jparser *p, uint8_t *out);
SL_API_DECL bool sl_jd_u16(sl_jparser *p, uint16_t *out);
SL_API_DECL bool sl_jd_u32(sl_jparser *p, uint32_t *out);
SL_API_DECL bool sl_jd_i64(sl_jparser *p, int64_t *out);
SL_API_DECL bool sl_jd_u64(sl_jparser *p, uint64_t *out);
SL_API_DECL bool sl_jd_int(sl_jparser *p, long long *out);

SL_API bool sl_jd_f64(sl_jparser *p, double *out);
SL_API bool sl_jd_f32(sl_jparser *p, float *out);

typedef struct { char *data; long long len, cap; } sl_json_sb;

SL_API void sl_json_sb_init(sl_json_sb *sb);
SL_API void sl_json_sb_reserve(sl_json_sb *sb, long long need);
SL_API void sl_json_sb_reserve_items(sl_json_sb *sb, long long count,
    long long per_item);
SL_API void sl_json_sb_append_n(sl_json_sb *sb, const char *s, long long n);
SL_API void sl_json_sb_append(sl_json_sb *sb, const char *s);
SL_API void sl_json_enc_bytes(sl_bytes *b, sl_json_sb *out);
SL_API void sl_json_enc_str(const char *s, sl_json_sb *out);
SL_API void sl_json_enc_decimal(long long l0, long long l1, long long l2,
    long long l3, long long l4, long long scale, bool neg, sl_json_sb *out);
SL_API void sl_json_enc_time(long long sec, long long nsec, sl_json_sb *out);
SL_API void sl_json_enc_i64(long long v, sl_json_sb *out);
SL_API void sl_json_enc_u64(unsigned long long v, sl_json_sb *out);
SL_API void sl_json_enc_f64(double v, sl_json_sb *out);
SL_API void sl_json_enc_f32(float v, sl_json_sb *out);
SL_API void sl_json_enc_bool(bool v, sl_json_sb *out);
SL_API void sl_json_enc_null(sl_json_sb *out);
SL_API const char *sl_json_map_key_at(sl_map *m, long long i);
SL_API void *sl_json_map_val_at(sl_map *m, long long i);

#endif
