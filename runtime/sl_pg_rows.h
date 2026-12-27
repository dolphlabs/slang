/* What sl_pg_rows.c gives the rest of the program: its types, macros and
 * prototypes. Read before sl_pg_rows.c itself, and by every unit of a split --dev
 * build (emit_runtime_file, src/codegen/program.c). */
#ifndef SL_PG_ROWS_H
#define SL_PG_ROWS_H

/* Typed pg.Rows views. Emitted only for pg.rows_as, after JSON and encoding.
 * No calls back into slang: partially decoded values live in native locals. */
typedef struct {
    sl_arr *columns, *types, *chunks, *locs, *lens;
    long long count;
    bool binary;
} sl_pgr_view;
typedef enum {
    SL_PGR_NULL, SL_PGR_STR, SL_PGR_NUM, SL_PGR_INT,
    SL_PGR_BOOL, SL_PGR_BYTES, SL_PGR_JSON, SL_PGR_TIME
} sl_pgr_kind;
typedef struct {
    sl_pgr_kind kind;
    const char *data;
    long long len, integer, oid;
    bool boolean, binary;
    char *owned;
} sl_pgr_cell;

SL_API bool sl_pgr_valid(sl_pgr_view *v, char **err);
SL_API bool sl_pgr_read(sl_pgr_view *v, long long row, long long col,
    sl_pgr_cell *out, char **err);
SL_API char *sl_pgr_text(sl_pgr_cell *cell);
SL_API bool sl_pgr_bytes(sl_pgr_cell *cell, sl_bytes **out, char **err);
SL_API char *sl_pgr_timestamp(sl_pgr_cell *cell);
SL_API void sl_pgr_value_done(sl_json_val *v, sl_json_val *scratch);
SL_API sl_json_val *sl_pgr_value(sl_pgr_cell *cell, sl_json_val *scratch,
    char **err);
SL_API size_t sl_pgr_stack_bytes(sl_pgr_view *view, size_t per_level);

#endif
