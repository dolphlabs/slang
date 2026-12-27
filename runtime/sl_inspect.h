/* What sl_inspect.c gives the rest of the program: its types, macros and
 * prototypes. Read before sl_inspect.c itself, and by every unit of a split --dev
 * build (emit_runtime_file, src/codegen/program.c). */
#ifndef SL_INSPECT_H
#define SL_INSPECT_H

typedef struct { char *data; long long len, cap; } sl_inspect_sb;

#define SL_INSPECT_MAX_DEPTH 8

SL_API void sl_inspect_sb_init(sl_inspect_sb *sb);
SL_API void sl_inspect_sb_append(sl_inspect_sb *sb, const char *s);
SL_API char *sl_inspect_sb_finish(sl_inspect_sb *sb);
SL_API void sl_inspect_i64(sl_inspect_sb *out, long long v);
SL_API void sl_inspect_u64(sl_inspect_sb *out, unsigned long long v);
SL_API void sl_inspect_f64(sl_inspect_sb *out, double v);
SL_API void sl_inspect_f32(sl_inspect_sb *out, float v);
SL_API void sl_inspect_bool(sl_inspect_sb *out, bool v);
SL_API void sl_inspect_str(sl_inspect_sb *out, const char *s);
SL_API void sl_inspect_bytes(sl_inspect_sb *out, sl_bytes *b);
SL_API void sl_inspect_fault(sl_inspect_sb *out, sl_fault f);
SL_API void sl_inspect_peer(sl_inspect_sb *out, sl_peer p);
SL_API void sl_inspect_until(sl_inspect_sb *out, sl_until u);
SL_API void sl_inspect_wire(sl_inspect_sb *out, sl_wire w);
SL_API void *sl_inspect_map_val_at(sl_map *m, long long i);

#endif
