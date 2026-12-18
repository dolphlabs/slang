/* json.decode / json.encode: monomorphized (de)serialization codegen.
 *
 * Every JSON-representable slang type maps to a C function with one
 * of two fixed signatures:
 *   decode: bool NAME(sl_json_val *v, <ctype_of T> *out, char **err);
 *   encode: void NAME(<ctype_of T> v, sl_json_sb *out);
 * Scalars (bool/str/int-like/float-like) are fixed functions already
 * defined in JSON_RUNTIME (runtime.c). Composite types
 * (opt[T]/[T]/map[str,V]/struct) are monomorphized here, one C
 * function per distinct slang type reached from a json.decode or
 * json.encode call site -- registered (and, for structs/opt/list/map,
 * recursively discovered through their element/field types) by
 * json_dec_fn/json_enc_fn, then emitted by emit_json_codecs. */

#include "../internal.h"

#include <stdlib.h>
#include <string.h>

/* timez.Time is read and written as an RFC 3339 string, by fixed runtime
 * helpers over its sec/nsec fields (runtime/sl_json.c says why in C);
 * the codecs below are one-line wrappers in the struct's own C type. */
static int is_json_time(const char *t) {
    return !strcmp(t, "timez.Time");
}

/* decimal.Decimal is read and written as an exact decimal string (and
 * read from a number by its text), by runtime helpers over its limbs:
 * see runtime/sl_json.c, "json: decimal.Decimal". */
static int is_json_decimal(const char *t) {
    return !strcmp(t, "decimal.Decimal");
}

static const char *json_scalar_dec_name(const char *t) {
    if (!strcmp(t, "bool")) return "sl_json_dec_bool";
    if (is_str(t)) return "sl_json_dec_str";
    if (is_bytes(t)) return "sl_json_dec_bytes";
    if (!strcmp(t, "i8")) return "sl_json_dec_i8";
    if (!strcmp(t, "i16")) return "sl_json_dec_i16";
    if (!strcmp(t, "i32")) return "sl_json_dec_i32";
    if (!strcmp(t, "u8")) return "sl_json_dec_u8";
    if (!strcmp(t, "u16")) return "sl_json_dec_u16";
    if (!strcmp(t, "u32")) return "sl_json_dec_u32";
    if (!strcmp(t, "u64")) return "sl_json_dec_u64";
    if (!strcmp(t, "f32")) return "sl_json_dec_f32";
    if (!strcmp(t, "float")) return "sl_json_dec_f64";
    /* Same 64-bit width, but not the same C type everywhere: int is
       long long, i64 and duration are int64_t (see sl_json_dec_int). */
    if (!strcmp(t, "int")) return "sl_json_dec_int";
    if (!strcmp(t, "i64") || !strcmp(t, "duration"))
        return "sl_json_dec_i64";
    return NULL;
}

/* The direct decoders (sl_jd_*, runtime/sl_json.c) for the same scalars. */
static const char *json_scalar_fast_name(const char *t) {
    const char *dec = json_scalar_dec_name(t);
    if (!dec)
        return NULL;
    /* sl_json_dec_<x> -> sl_jd_<x>; f64 keeps its name on both sides */
    return xasprintf("sl_jd_%s", dec + strlen("sl_json_dec_"));
}

/* Every type json_dec_fn registers has a direct decoder too:
 *   bool NAME(sl_jparser *p, <ctype_of T> *out);
 * which reads the input straight into T and returns false, with no error
 * built, on anything it does not accept; the call site then decodes again
 * through the tree decoder for the error. */
const char *json_fast_dec_fn(CG *cg, const char *t) {
    const char *scalar = json_scalar_fast_name(t);
    if (scalar)
        return scalar;
    (void)cg;
    return xasprintf("sl_jdf_%s", sanitize_pkg(t));
}

static const char *json_scalar_enc_name(const char *t) {
    if (!strcmp(t, "bool")) return "sl_json_enc_bool";
    if (is_str(t)) return "sl_json_enc_str";
    if (is_bytes(t)) return "sl_json_enc_bytes";
    if (is_int(t)) return is_signed_int(t) ? "sl_json_enc_i64" : "sl_json_enc_u64";
    if (!strcmp(t, "f32")) return "sl_json_enc_f32";
    if (is_flt(t)) return "sl_json_enc_f64";
    return NULL;
}

/* Fixed encode helpers take a widened C type (long long / unsigned
 * long long / double); narrower slang scalar types need an explicit
 * cast at the call site. Composite/bool/str values pass through
 * unchanged -- their encode function takes the exact ctype_of(t). */
static char *json_enc_arg(const char *t, const char *val) {
    if (is_int(t))
        return xasprintf(is_signed_int(t) ? "(long long)(%s)"
                                          : "(unsigned long long)(%s)",
                         val);
    if (is_flt(t))
        return xasprintf("(double)(%s)", val);
    return xstrdup(val);
}

static JsonInst *json_find(CG *cg, const char *t) {
    for (int i = 0; i < cg->json.count; i++)
        if (!strcmp(cg->json.items[i].slang_type, t))
            return &cg->json.items[i];
    return NULL;
}

static JsonInst *json_reserve(CG *cg, const char *t) {
    JsonInst *existing = json_find(cg, t);
    if (existing)
        return existing;
    if (cg->json.count == cg->json.cap) {
        cg->json.cap = cg->json.cap ? cg->json.cap * 2 : 8;
        cg->json.items = (JsonInst *)xrealloc(
            cg->json.items, cg->json.cap * sizeof(JsonInst));
    }
    JsonInst *it = &cg->json.items[cg->json.count++];
    it->slang_type = xstrdup(t);
    it->dec_name = NULL;
    it->enc_name = NULL;
    return it;
}

/* Struct field tag helpers. */
static const char *json_wire_name(StructDef *sd, int i) {
    return (sd->json_names && sd->json_names[i]) ? sd->json_names[i]
                                                  : sd->fields[i];
}

static int json_is_skipped(StructDef *sd, int i) {
    return sd->json_skip && sd->json_skip[i];
}

static int json_is_omitted(StructDef *sd, int i) {
    return sd->json_omit && sd->json_omit[i];
}

static int json_is_omittable(const char *t) {
    return is_opt(t) || is_str(t) || is_bytes(t) || is_arr(t) || is_map(t) ||
           !strcmp(t, "bool") || is_int(t) || is_flt(t) ||
           !strcmp(t, "duration");
}

static int json_has_zero_val(const char *t) {
    return is_opt(t) || is_str(t) || is_bytes(t) || !strcmp(t, "bool") ||
           is_int(t) || is_flt(t) || !strcmp(t, "duration");
}

static char *json_skip_zero_expr(CG *cg, const char *t) {
    if (is_opt(t))
        return xasprintf("(%s){ .has = false }", opt_cname(cg, opt_inner(t)));
    if (is_str(t))
        return xstrdup("\"\"");
    if (is_bytes(t))
        return xstrdup("(&sl_bytes_empty)");
    if (!strcmp(t, "bool"))
        return xstrdup("false");
    if (is_flt(t))
        return xstrdup("0.0");
    return xstrdup("0");
}

static char *json_omit_cond(const char *t, const char *val) {
    if (is_opt(t))
        return xasprintf("(%s).has", val);
    if (is_str(t))
        return xasprintf("(%s)[0] != '\\0'", val);
    if (is_bytes(t) || is_arr(t))
        return xasprintf("(%s)->len > 0", val);
    if (is_map(t))
        return xasprintf("(%s)->count > 0", val);
    if (!strcmp(t, "bool"))
        return xasprintf("(%s)", val);
    return xasprintf("(%s) != 0", val);
}

/* Both struct kinds have codecs (fix-gc.md 2.1). */
static const char *json_field_sel(StructDef *sd) {
    return sd->is_gc ? "->" : ".";
}

/* A zero initializer for a decode target held in a C local: a value
 * struct, an opt and a result (both held by value) need braces. */
static const char *json_zero_init(CG *cg, const char *t) {
    if (is_opt(t) || is_result(t))
        return "{0}";
    StructDef *sd = struct_find_canon(cg, t);
    return sd && !sd->is_gc ? "{}" : "0";
}

/* The walk behind json_level_bytes: a depth-first search over the struct
 * types reachable from the target, each struct visited once. A struct
 * reached again while it is still on the path (gray) closes a cycle,
 * which is what makes a decoder recurse on the data rather than on the
 * type; one already finished (black) has nothing new to find. Also
 * records the most fields of any struct reached. */
typedef struct {
    const char **name;
    char *gray; /* 1 while on the current path, 0 once finished */
    int n, cap;
    int cyclic, max_fields;
} JsonWalk;

static void json_type_walk(CG *cg, const char *t, JsonWalk *w) {
    while (is_opt(t) || is_arr(t) || is_map(t)) {
        if (is_opt(t)) {
            t = opt_inner(t);
        } else if (is_arr(t)) {
            t = arr_elem(t);
        } else {
            char *k, *v;
            map_kv(t, &k, &v);
            t = v;
        }
    }
    if (json_scalar_dec_name(t) || is_enum(cg, t))
        return;
    StructDef *sd = struct_find_canon(cg, t);
    if (!sd)
        return;
    for (int i = 0; i < w->n; i++)
        if (!strcmp(w->name[i], sd->canonical)) {
            if (w->gray[i])
                w->cyclic = 1;
            return;
        }
    if (w->n == w->cap) {
        w->cap = w->cap ? w->cap * 2 : 16;
        w->name = (const char **)xrealloc(w->name, sizeof(char *) * (size_t)w->cap);
        w->gray = (char *)xrealloc(w->gray, (size_t)w->cap);
    }
    int me = w->n++;
    w->name[me] = sd->canonical;
    w->gray[me] = 1;
    if (sd->nfields > w->max_fields)
        w->max_fields = sd->nfields;
    for (int i = 0; i < sd->nfields; i++) {
        if (json_is_skipped(sd, i))
            continue;
        json_type_walk(cg, sd->ftypes[i], w);
    }
    w->gray[me] = 0;
}

/* Stack bytes one level of nesting can cost when decoding into `t`, or 0
 * when `t` is not recursive. Only a type that contains itself -- a struct
 * holding opt[Self], [Self] or map[str]Self, directly or through other
 * types -- has decoders (sl_jdf_*, sl_json_dec_*) that call themselves
 * once per level of the input, so only its json.decode call sites pay
 * for a depth check (sl_json_stack_for, runtime/sl_json.c).
 *
 * The number comes from real frames: slangc --keep-c, then objdump -d,
 * reading the stack adjustment (push/sub on x86_64, stp/sub on arm64) of
 * every function in the recursion cycle, for structs of 1, 4, 16 and 48
 * int fields reached through opt, list and map:
 *
 *   struct decoder sl_jdf_*   1 field   4      16     48
 *     gcc-13 -O3 x86_64        128-144  176-192 272-304 560-592
 *     gcc-13 -O3 arm64         144-160  176-192 368-384 880-896
 *     Apple clang -O3 -flto    128-144  176-192 368     880
 *   tree decoder sl_json_dec_*: 64-160, any field count
 *   wrappers in the cycle (opt / list / map): 32-48 / 48-112 / 56-80
 *
 * The struct decoder grows 16 bytes a field (each field's value and its
 * `seen` flag are locals) on top of about 160; one level of nesting is at
 * most that frame plus an opt and a list or map wrapper, about 160 more.
 * The direct and tree decoders run one after the other, never nested, so
 * the larger counts, not the sum. Doubled for compilers and flags not
 * measured: 640 + 32 per field. Anything a decoder calls at the bottom
 * (sl_jd_skip, string and number readers, snprintf for an error) is
 * covered by sl_rt_stack_reserve's own probe and guard margins. */
int json_decode_stack_bytes(CG *cg, const char *t) {
    JsonWalk w = {0};
    json_type_walk(cg, t, &w);
    free(w.name);
    free(w.gray);
    return w.cyclic ? 640 + 32 * w.max_fields : 0;
}

/* Bytes json.encode of `t` always writes, whatever the values: field
 * names and punctuation (the skeleton) plus fixed-width scalar slots
 * (an i64 is at most 20 bytes, and sl_json_enc_i64 reserves that; a
 * float's %g rarely passes 24). Variable-length contents (str bodies,
 * list/map elements) count 0, and a recursive type stops at the cycle
 * with its brackets counted: an underestimate only grows as before, so
 * the hint changes allocation, never output. The encode call site
 * reserves it up front, turning a ~200-byte quote response's 64->128
 * ->256 climb into one allocation. */
static long long json_enc_hint_w(CG *cg, const char *t, int depth) {
    if (!strcmp(t, "bool")) return 5;
    if (is_str(t) || is_bytes(t)) return 2;
    if (is_int(t)) return 20;
    if (is_flt(t)) return 24;
    if (is_opt(t)) {
        char *inner = opt_inner(t);
        long long h = json_enc_hint_w(cg, inner, depth + 1);
        return h > 4 ? h : 4;
    }
    if (is_arr(t) || is_map(t)) return 2;
    if (is_enum(cg, t)) return 16;
    if (is_json_decimal(t)) return 42; /* 38 digits, sign, point, quotes */
    if (depth > 8) return 2;
    StructDef *sd = struct_find_canon(cg, t);
    if (!sd) return 0;
    long long h = 2; /* the braces */
    for (int i = 0; i < sd->nfields; i++) {
        if (json_is_skipped(sd, i) || json_is_omitted(sd, i))
            continue;
        const char *wire = json_wire_name(sd, i);
        h += (long long)strlen(wire) + 2 + 1 + 1; /* "name":, */
        h += json_enc_hint_w(cg, sd->ftypes[i], depth + 1);
    }
    return h;
}

static long long json_enc_hint(CG *cg, const char *t) {
    return json_enc_hint_w(cg, t, 0);
}

const char *json_dec_fn(CG *cg, const char *t, int line) {
    const char *scalar = json_scalar_dec_name(t);
    if (scalar)
        return scalar;

    /* Reserve (or fetch) this type's slot BEFORE recursing into its
     * element/field types, so a self-referential struct reached
     * through opt[Self] finds its own in-progress entry instead of
     * recursing forever. */
    JsonInst *it = json_reserve(cg, t);
    if (it->dec_name)
        return it->dec_name;
    it->dec_name = xasprintf("sl_json_dec_%s", sanitize_pkg(t));

    if (is_opt(t)) {
        char *inner = opt_inner(t);
        json_dec_fn(cg, inner, line); /* registers the inner codec */
    } else if (is_arr(t)) {
        json_dec_fn(cg, arr_elem(t), line);
    } else if (is_map(t)) {
        char *k, *v;
        map_kv(t, &k, &v);
        if (!is_str(k))
            cg_error(line,
                     "cannot json.decode into map[%s]%s: JSON object keys "
                     "must be str (got map[%s]...)",
                     k, v, k);
        json_dec_fn(cg, v, line);
    } else if (is_tagged_enum(cg, t)) {
        cg_error(line,
                 "cannot json.decode tagged enum '%s': convert via 'switch'",
                 enum_find_canon(cg, t)->name);
    } else if (is_enum(cg, t) || is_json_time(t) || is_json_decimal(t)) {
        /* leaf scalar: no element/field types to recurse into */
    } else {
        StructDef *sd = struct_find_canon(cg, t);
        if (!sd)
            cg_error(line,
                     "cannot json.decode into type '%s': not representable "
                     "in JSON (rawptr, chan, and result aren't supported)",
                     t);
        for (int i = 0; i < sd->nfields; i++) {
            const char *ft = sd->ftypes[i];
            if (json_is_skipped(sd, i)) {
                if (!json_has_zero_val(ft))
                    cg_error(line,
                             "cannot json.decode struct '%s': field '%s' has "
                             "tag json:\"-\" and type '%s' has no zero value; "
                             "wrap it in opt[%s]",
                             sd->name, sd->fields[i], ft, ft);
                continue;
            }
            json_dec_fn(cg, ft, line);
        }
    }
    return it->dec_name;
}

const char *json_enc_fn(CG *cg, const char *t, int line) {
    const char *scalar = json_scalar_enc_name(t);
    if (scalar)
        return scalar;

    JsonInst *it = json_reserve(cg, t);
    if (it->enc_name)
        return it->enc_name;
    it->enc_name = xasprintf("sl_json_enc_%s", sanitize_pkg(t));

    if (is_opt(t)) {
        char *inner = opt_inner(t);
        json_enc_fn(cg, inner, line);
    } else if (is_arr(t)) {
        json_enc_fn(cg, arr_elem(t), line);
    } else if (is_map(t)) {
        char *k, *v;
        map_kv(t, &k, &v);
        if (!is_str(k))
            cg_error(line,
                     "cannot json.encode map[%s]%s: JSON object keys must "
                     "be str (got map[%s]...)",
                     k, v, k);
        json_enc_fn(cg, v, line);
    } else if (is_tagged_enum(cg, t)) {
        cg_error(line,
                 "cannot json.encode tagged enum '%s': convert via 'switch'",
                 enum_find_canon(cg, t)->name);
    } else if (is_enum(cg, t) || is_json_time(t) || is_json_decimal(t)) {
        /* leaf scalar: no element/field types to recurse into */
    } else {
        StructDef *sd = struct_find_canon(cg, t);
        if (!sd)
            cg_error(line,
                     "cannot json.encode type '%s': not representable in "
                     "JSON (rawptr, chan, and result aren't supported)",
                     t);
        for (int i = 0; i < sd->nfields; i++) {
            const char *ft = sd->ftypes[i];
            if (json_is_skipped(sd, i))
                continue;
            if (json_is_omitted(sd, i) && !json_is_omittable(ft))
                cg_error(line,
                         "cannot json.encode struct '%s': field '%s' has "
                         "omitempty on non-omittable type '%s'; wrap it in "
                         "opt[%s] or remove omitempty",
                         sd->name, sd->fields[i], ft, ft);
            json_enc_fn(cg, ft, line);
        }
    }
    return it->enc_name;
}

/* ------------------------------------------------------------------ */
/* Emission                                                             */
/* ------------------------------------------------------------------ */

static void emit_json_dec_body(CG *cg, JsonInst *it) {
    const char *t = it->slang_type;
    const char *ct = ctype_of(cg, t);
    emit_guardable_open(cg, "bool", it->dec_name,
                        xasprintf("sl_json_val *v, %s *out, char **err", ct),
                        "v, out, err");
    cg->indent++;
    if (is_json_time(t)) {
        emit_line(cg, "return sl_json_dec_time(v, &out->sec, &out->nsec, err);");
        cg->indent--;
        emit_guardable_close(cg);
        return;
    }
    if (is_json_decimal(t)) {
        emit_line(cg, "sl_jdec d;");
        emit_line(cg, "if (!sl_json_dec_decimal(v, &d, err)) return false;");
        emit_line(cg, "out->l0 = d.l[0]; out->l1 = d.l[1]; out->l2 = d.l[2];");
        emit_line(cg, "out->l3 = d.l[3]; out->l4 = d.l[4];");
        emit_line(cg, "out->scale = d.scale; out->neg = d.neg;");
        emit_line(cg, "return true;");
        cg->indent--;
        emit_guardable_close(cg);
        return;
    }

    if (is_opt(t)) {
        char *inner = opt_inner(t);
        const char *oname = opt_cname(cg, inner);
        const char *innerfn = json_dec_fn(cg, inner, 0);
        const char *otrace = type_has_gc_roots(cg, inner)
                                  ? xasprintf("sl_gc_trace_%s", oname)
                                  : "NULL";
        /* An opt is a value: null decodes to none, anything else to
         * some(inner), with nothing allocated for the opt itself. */
        (void)otrace;
        emit_line(cg, "if (v->kind == SL_JV_NULL) {");
        cg->indent++;
        emit_line(cg, "*out = (%s){ .has = false };", oname);
        emit_line(cg, "return true;");
        cg->indent--;
        emit_line(cg, "}");
        emit_line(cg, "%s o = { .has = true };", oname);
        emit_line(cg, "if (!%s(v, &o.v, err)) return false;", innerfn);
        emit_line(cg, "*out = o;");
        emit_line(cg, "return true;");
    } else if (is_arr(t)) {
        char *elem = arr_elem(t);
        const char *ect = ctype_of(cg, elem);
        const char *elemfn = json_dec_fn(cg, elem, 0);
        emit_line(cg, "if (v->kind != SL_JV_ARR) {");
        cg->indent++;
        emit_line(
            cg,
            "*err = sl_json_errf(\"expected an array, got %%s\", "
            "sl_json_kind_name(v));");
        emit_line(cg, "return false;");
        cg->indent--;
        emit_line(cg, "}");
        emit_line(cg, "sl_arr *a = sl_arr_new(sizeof(%s), %d);", ect,
                  /* Same elem flag fix as gen_list: interior pointers. */
                  elem_trace_flag(cg, elem));
        emit_line(cg, "for (long long i = 0; i < v->as.arr.len; i++) {");
        cg->indent++;
        emit_line(cg, "%s tmp;", ect);
        emit_line(cg, "if (!%s(v->as.arr.items[i], &tmp, err)) {", elemfn);
        cg->indent++;
        emit_line(cg, "char ctx[32];");
        emit_line(cg, "snprintf(ctx, sizeof(ctx), \"index %%lld\", i);");
        emit_line(cg, "*err = sl_json_wrap_err(ctx, *err);");
        /* the list built so far, and what it holds, is nobody's */
        if (codegen_get_mem_mode() == SL_MEM_MODE_TRITIER)
            emit_line(cg, "sl_release((void *)a);");
        emit_line(cg, "return false;");
        cg->indent--;
        emit_line(cg, "}");
        emit_line(cg, "sl_arr_push(a, &tmp, sizeof(%s));", ect);
        cg->indent--;
        emit_line(cg, "}");
        emit_line(cg, "*out = a;");
        emit_line(cg, "return true;");
    } else if (is_map(t)) {
        char *k, *v;
        map_kv(t, &k, &v);
        (void)k; /* validated to be str in json_dec_fn */
        const char *vct = ctype_of(cg, v);
        const char *valfn = json_dec_fn(cg, v, 0);
        emit_line(cg, "if (v->kind != SL_JV_OBJ) {");
        cg->indent++;
        emit_line(
            cg,
            "*err = sl_json_errf(\"expected an object, got %%s\", "
            "sl_json_kind_name(v));");
        emit_line(cg, "return false;");
        cg->indent--;
        emit_line(cg, "}");
        emit_line(cg, "sl_map *m = sl_map_new(sizeof(const char *), "
                       "sizeof(%s), 1, %d, %d);",
                  vct, elem_trace_flag(cg, "str"), elem_trace_flag(cg, v));
        emit_line(cg, "for (long long i = 0; i < v->as.obj.len; i++) {");
        cg->indent++;
        emit_line(cg, "%s tmp;", vct);
        emit_line(cg, "if (!%s(v->as.obj.vals[i], &tmp, err)) {", valfn);
        cg->indent++;
        emit_line(cg, "*err = sl_json_wrap_err(v->as.obj.keys[i], *err);");
        if (codegen_get_mem_mode() == SL_MEM_MODE_TRITIER)
            emit_line(cg, "sl_release((void *)m);");
        emit_line(cg, "return false;");
        cg->indent--;
        emit_line(cg, "}");
        emit_line(cg, "const char *k = v->as.obj.keys[i];");
        /* The map takes a reference of its own: the tree is freed after
           the decode (sl_json_tree_free), and releases its keys. */
        if (codegen_get_mem_mode() == SL_MEM_MODE_TRITIER)
            emit_line(cg, "sl_retain_str((const void *)k);");
        emit_line(cg, "sl_map_put(m, &k, &tmp);");
        cg->indent--;
        emit_line(cg, "}");
        emit_line(cg, "*out = m;");
        emit_line(cg, "return true;");
    } else if (is_enum(cg, t)) {
        char *m = mangle_enum(t);
        EnumDef *ed = enum_find_canon(cg, t);
        emit_line(cg, "if (v->kind != SL_JV_STR) {");
        cg->indent++;
        emit_line(cg,
                  "*err = sl_json_errf(\"expected a string, got %%s\", "
                  "sl_json_kind_name(v));");
        emit_line(cg, "return false;");
        cg->indent--;
        emit_line(cg, "}");
        emit_line(cg, "int32_t idx;");
        emit_line(cg, "if (!sl_enum_from_str(v->as.str, %s_names, %d, &idx)) {",
                  m, ed->nvariants);
        cg->indent++;
        emit_line(cg,
                  "*err = sl_json_errf(\"not a valid %s: %%s\", v->as.str);",
                  ed->name);
        emit_line(cg, "return false;");
        cg->indent--;
        emit_line(cg, "}");
        emit_line(cg, "*out = (int32_t)%s_values[idx];", m);
        emit_line(cg, "return true;");
    } else {
        StructDef *sd = struct_find_canon(cg, t);
        const char *sname = mangle_struct(t);
        emit_line(cg, "if (v->kind != SL_JV_OBJ) {");
        cg->indent++;
        emit_line(
            cg,
            "*err = sl_json_errf(\"expected an object, got %%s\", "
            "sl_json_kind_name(v));");
        emit_line(cg, "return false;");
        cg->indent--;
        emit_line(cg, "}");
        if (sd->is_gc)
            emit_line(cg, "%s *tmp = %s;", sname, gc_struct_alloc_expr(cg, sd));
        else
            emit_line(cg, "%s *tmp = out; /* a value struct: the caller's "
                           "storage */", sname);
        int has_active = 0;
        for (int i = 0; i < sd->nfields; i++)
            if (!json_is_skipped(sd, i)) {
                has_active = 1;
                break;
            }
        if (has_active)
            emit_line(cg, "sl_json_val *fv;");
        /* On a field's failure, what was decoded before it is released: a
           gc struct whole (zero-filled, so its unset fields are no-ops), a
           value struct -- the caller's storage, unset fields undefined --
           field by field. A rejected 511-deep chain leaked every level. */
        int rc_mode = codegen_get_mem_mode() == SL_MEM_MODE_TRITIER;
        StrBuf undo;
        sb_init(&undo);
        sb_append(&undo, "");
        if (rc_mode && sd->is_gc)
            sb_append(&undo, "sl_release((void *)tmp); ");
        for (int i = 0; i < sd->nfields; i++) {
            const char *ft = sd->ftypes[i];
            const char *fname = sanitize_ident(sd->fields[i]);
            if (json_is_skipped(sd, i)) {
                emit_line(cg, "tmp->%s = %s;", fname,
                          json_skip_zero_expr(cg, ft));
                continue;
            }
            const char *wire = json_wire_name(sd, i);
            emit_line(cg, "fv = sl_json_obj_get(v, \"%s\");", wire);
            emit_line(cg, "if (!fv) {");
            cg->indent++;
            if (is_opt(ft)) {
                const char *inner_t = opt_inner(ft);
                const char *oname = opt_cname(cg, inner_t);
                const char *otrace = type_has_gc_roots(cg, inner_t)
                                          ? xasprintf("sl_gc_trace_%s", oname)
                                          : "NULL";
                (void)otrace;
                emit_line(cg, "tmp->%s = (%s){ .has = false };", fname, oname);
            } else {
                emit_line(cg,
                          "*err = sl_json_errf(\"missing required field "
                          "'%%s'\", \"%s\");",
                          wire);
                emit_line(cg, "%sreturn false;", undo.data);
            }
            cg->indent--;
            emit_line(cg, "} else {");
            cg->indent++;
            const char *fct = ctype_of(cg, ft);
            const char *ffn = json_dec_fn(cg, ft, 0);
            emit_line(cg, "%s ftmp;", fct);
            emit_line(cg, "if (!%s(fv, &ftmp, err)) {", ffn);
            cg->indent++;
            emit_line(cg, "*err = sl_json_wrap_err(\"field '%s'\", *err);",
                      wire);
            emit_line(cg, "%sreturn false;", undo.data);
            cg->indent--;
            emit_line(cg, "}");
            emit_line(cg, "tmp->%s = ftmp;", fname);
            cg->indent--;
            emit_line(cg, "}");
            if (rc_mode && !sd->is_gc)
                sb_append(&undo, rc_val_op_str(cg, xasprintf("tmp->%s", fname),
                                               ft, 0));
        }
        if (sd->is_gc)
            emit_line(cg, "*out = tmp;");
        emit_line(cg, "return true;");
    }

    cg->indent--;
    emit_guardable_close(cg);
}

/* The direct decoder for a composite type. Values are decoded before the
 * object that holds them is allocated, and the object is filled at once:
 * a collection in between could otherwise promote the holder and leave it
 * pointing at young values with no barrier. Lists and maps are the
 * exception, filled through sl_arr_push/sl_map_put, which barrier. */
static void emit_json_fast_body(CG *cg, JsonInst *it) {
    const char *t = it->slang_type;
    const char *ct = ctype_of(cg, t);
    emit_guardable_open(cg, "bool", json_fast_dec_fn(cg, t),
                        xasprintf("sl_jparser *p, %s *out", ct), "p, out");
    cg->indent++;
    if (is_json_time(t)) {
        emit_line(cg, "return sl_jd_time(p, &out->sec, &out->nsec);");
        cg->indent--;
        emit_guardable_close(cg);
        return;
    }
    if (is_json_decimal(t)) {
        emit_line(cg, "sl_jdec d;");
        emit_line(cg, "if (!sl_jd_decimal(p, &d)) return false;");
        emit_line(cg, "out->l0 = d.l[0]; out->l1 = d.l[1]; out->l2 = d.l[2];");
        emit_line(cg, "out->l3 = d.l[3]; out->l4 = d.l[4];");
        emit_line(cg, "out->scale = d.scale; out->neg = d.neg;");
        emit_line(cg, "return true;");
        cg->indent--;
        emit_guardable_close(cg);
        return;
    }

    if (is_opt(t)) {
        char *inner = opt_inner(t);
        const char *oname = opt_cname(cg, inner);
        const char *ict = ctype_of(cg, inner);
        const char *otrace = type_has_gc_roots(cg, inner)
                                  ? xasprintf("sl_gc_trace_%s", oname)
                                  : "NULL";
        (void)otrace;
        emit_line(cg, "if (sl_jd_peek(p) == 'n') {");
        cg->indent++;
        emit_line(cg, "if (!sl_jd_null(p)) return false;");
        emit_line(cg, "*out = (%s){ .has = false };", oname);
        emit_line(cg, "return true;");
        cg->indent--;
        emit_line(cg, "}");
        emit_line(cg, "%s v;", ict);
        emit_line(cg, "if (!%s(p, &v)) return false;", json_fast_dec_fn(cg, inner));
        emit_line(cg, "*out = (%s){ .has = true, .v = v };", oname);
        emit_line(cg, "return true;");
    } else if (is_arr(t) || is_map(t)) {
        int arr = is_arr(t);
        const char *et;
        if (arr) {
            et = arr_elem(t);
        } else {
            char *k, *v;
            map_kv(t, &k, &v);
            et = v;
        }
        const char *ect = ctype_of(cg, et);
        const char *close = arr ? "']'" : "'}'";
        emit_line(cg, "if (!sl_jd_open(p, %s)) return false;", arr ? "'['" : "'{'");
        if (arr)
            emit_line(cg, "sl_arr *c = sl_arr_new(sizeof(%s), %d);", ect,
                      elem_trace_flag(cg, et));
        else
            emit_line(cg, "sl_map *c = sl_map_new(sizeof(const char *), "
                           "sizeof(%s), 1, %d, %d);",
                      ect, elem_trace_flag(cg, "str"), elem_trace_flag(cg, et));
        emit_line(cg, "if (!sl_jd_empty(p, %s)) {", close);
        cg->indent++;
        emit_line(cg, "for (;;) {");
        cg->indent++;
        /* A rejected input drops what was built of it (the container
           releases the elements it holds): it used to leak, on every
           json.decode the direct decoder declined part-way. */
        int rc_mode = codegen_get_mem_mode() == SL_MEM_MODE_TRITIER;
        const char *bail = rc_mode ? "{ sl_release((void *)c); return false; }"
                                   : "return false;";
        if (!arr) {
            /* a map keeps its keys, so each is its own string */
            emit_line(cg, "if (!sl_jd_eat(p, '\"')) %s", bail);
            emit_line(cg, "const char *k = sl_jparse_string_raw(p);");
            emit_line(cg, "if (!k) %s", bail);
            emit_line(cg, "if (!sl_jd_eat(p, ':')) { %s%s }",
                      rc_mode ? "sl_release_str((void *)k); " : "", bail);
        }
        emit_line(cg, "%s tmp;", ect);
        emit_line(cg, "if (!%s(p, &tmp)) { %s%s }", json_fast_dec_fn(cg, et),
                  (!arr && rc_mode) ? "sl_release_str((void *)k); " : "", bail);
        if (arr)
            emit_line(cg, "sl_arr_push(c, &tmp, sizeof(%s));", ect);
        else
            emit_line(cg, "sl_map_put(c, &k, &tmp);");
        emit_line(cg, "bool done;");
        emit_line(cg, "if (sl_jd_more(p, %s, &done)) continue;", close);
        emit_line(cg, "if (!done) %s", bail);
        emit_line(cg, "break;");
        cg->indent--;
        emit_line(cg, "}");
        cg->indent--;
        emit_line(cg, "}");
        emit_line(cg, "*out = c;");
        emit_line(cg, "return true;");
    } else if (is_enum(cg, t)) {
        char *m = mangle_enum(t);
        EnumDef *ed = enum_find_canon(cg, t);
        emit_line(cg, "const char *s;");
        emit_line(cg, "int32_t idx;");
        /* the name is only looked up */
        emit_line(cg, "if (!sl_jd_str(p, &s)) return false;");
        emit_line(cg, "bool _sl_known = sl_enum_from_str(s, %s_names, %d, &idx);",
                  m, ed->nvariants);
        if (codegen_get_mem_mode() == SL_MEM_MODE_TRITIER)
            emit_line(cg, "sl_release_str((void *)s);");
        emit_line(cg, "if (!_sl_known) return false;");
        emit_line(cg, "*out = (int32_t)%s_values[idx];", m);
        emit_line(cg, "return true;");
    } else {
        StructDef *sd = struct_find_canon(cg, t);
        const char *sname = mangle_struct(t);
        emit_line(cg, "if (!sl_jd_open(p, '{')) return false;");
        int *active = (int *)xmalloc(
            sizeof(int) * (size_t)(sd->nfields ? sd->nfields : 1));
        int nactive = 0;
        for (int i = 0; i < sd->nfields; i++) {
            if (json_is_skipped(sd, i)) {
                emit_line(cg, "%s f%d = %s;", ctype_of(cg, sd->ftypes[i]), i,
                          json_skip_zero_expr(cg, sd->ftypes[i]));
            } else {
                active[nactive++] = i;
                emit_line(cg, "%s f%d = %s;", ctype_of(cg, sd->ftypes[i]), i,
                          json_zero_init(cg, sd->ftypes[i]));
                emit_line(cg, "bool seen%d = false;", i);
            }
        }
        emit_line(cg, "if (!sl_jd_empty(p, '}')) {");
        cg->indent++;
        if (nactive) {
            /* nx: the active field expected next. */
            emit_line(cg, "int nx = 0;");
            emit_line(cg, "for (;;) {");
            cg->indent++;
            emit_line(cg, "int hit = -1;");
            emit_line(cg, "int r = 0;");
            emit_line(cg, "switch (nx) {");
            for (int k = 0; k < nactive; k++) {
                const char *fn = json_wire_name(sd, active[k]);
                emit_line(cg, "case %d: r = sl_jd_key_is(p, \"\\\"%s\\\"\", %d); break;",
                          k, fn, (int)strlen(fn) + 2);
            }
            emit_line(cg, "default: break;");
            emit_line(cg, "}");
            emit_line(cg, "if (r < 0) goto _sl_fail;");
            emit_line(cg, "if (r > 0) {");
            cg->indent++;
            emit_line(cg, "hit = nx;");
            cg->indent--;
            emit_line(cg, "} else {");
            cg->indent++;
            emit_line(cg, "const char *k;");
            emit_line(cg, "long long kn;");
            emit_line(cg, "if (!sl_jd_key(p, &k, &kn)) goto _sl_fail;");
            for (int k = 0; k < nactive; k++) {
                const char *fn = json_wire_name(sd, active[k]);
                emit_line(cg, "%sif (kn == %d && sl_jbytes_eq(k, \"%s\", %d)) hit = %d;",
                          k ? "else " : "", (int)strlen(fn), fn,
                          (int)strlen(fn), k);
            }
            cg->indent--;
            emit_line(cg, "}");
            emit_line(cg, "switch (hit) {");
            for (int k = 0; k < nactive; k++) {
                int fi = active[k];
                emit_line(cg, "case %d:", k);
                cg->indent++;
                emit_line(cg, "if (seen%d) {", fi);
                cg->indent++;
                emit_line(cg, "if (!sl_jd_skip(p)) goto _sl_fail;");
                cg->indent--;
                emit_line(cg, "} else {");
                cg->indent++;
                emit_line(cg, "if (!%s(p, &f%d)) goto _sl_fail;",
                          json_fast_dec_fn(cg, sd->ftypes[fi]), fi);
                emit_line(cg, "seen%d = true;", fi);
                cg->indent--;
                emit_line(cg, "}");
                emit_line(cg, "nx = %d;", k + 1);
                emit_line(cg, "break;");
                cg->indent--;
            }
            emit_line(cg, "default:");
            cg->indent++;
            emit_line(cg, "if (!sl_jd_skip(p)) goto _sl_fail;");
            emit_line(cg, "break;");
            cg->indent--;
            emit_line(cg, "}");
        } else {
            emit_line(cg, "for (;;) {");
            cg->indent++;
            emit_line(cg, "const char *k;");
            emit_line(cg, "long long kn;");
            emit_line(cg, "if (!sl_jd_key(p, &k, &kn)) goto _sl_fail;");
            emit_line(cg, "(void)k;");
            emit_line(cg, "(void)kn;");
            emit_line(cg, "if (!sl_jd_skip(p)) goto _sl_fail;");
        }
        emit_line(cg, "bool done;");
        emit_line(cg, "if (sl_jd_more(p, '}', &done)) continue;");
        emit_line(cg, "if (!done) goto _sl_fail;");
        emit_line(cg, "break;");
        cg->indent--;
        emit_line(cg, "}");
        cg->indent--;
        emit_line(cg, "}");
        for (int k = 0; k < nactive; k++) {
            int i = active[k];
            const char *ft = sd->ftypes[i];
            if (is_opt(ft)) {
                /* absent: none, like the tree decoder */
                const char *inner_t = opt_inner(ft);
                const char *oname = opt_cname(cg, inner_t);
                const char *otrace = type_has_gc_roots(cg, inner_t)
                                          ? xasprintf("sl_gc_trace_%s", oname)
                                          : "NULL";
                (void)otrace;
                emit_line(cg, "if (!seen%d) f%d = (%s){ .has = false };", i, i, oname);
            } else {
                emit_line(cg, "if (!seen%d) goto _sl_fail;", i);
            }
        }
        if (sd->is_gc) {
            emit_line(cg, "%s *s = %s;", sname, gc_struct_alloc_expr(cg, sd));
            for (int i = 0; i < sd->nfields; i++)
                emit_line(cg, "s->%s = f%d;", sanitize_ident(sd->fields[i]),
                          i);
            emit_line(cg, "*out = s;");
        } else {
            /* A value struct is filled in place: no allocation. */
            for (int i = 0; i < sd->nfields; i++)
                emit_line(cg, "out->%s = f%d;", sanitize_ident(sd->fields[i]),
                          i);
        }
        emit_line(cg, "return true;");
        /* A field already decoded is released when a later part of the
           object fails: the input was rejected, and nothing holds it. */
        emit_line(cg, "_sl_fail:");
        for (int k = 0; k < nactive; k++) {
            int i = active[k];
            char *rel = rc_val_op_str(cg, xasprintf("f%d", i), sd->ftypes[i], 0);
            if (rel[0])
                emit_line(cg, "if (seen%d) { %s}", i, rel);
        }
        free(active);
        emit_line(cg, "return false;");
    }

    cg->indent--;
    emit_guardable_close(cg);
}

static void emit_json_enc_body(CG *cg, JsonInst *it) {
    const char *t = it->slang_type;
    const char *ct = ctype_of(cg, t);
    emit_guardable_open(cg, "void", it->enc_name,
                        xasprintf("%s v, sl_json_sb *out", ct), "v, out");
    cg->indent++;
    if (is_json_time(t)) {
        emit_line(cg, "sl_json_enc_time(v.sec, v.nsec, out);");
        cg->indent--;
        emit_guardable_close(cg);
        return;
    }
    if (is_json_decimal(t)) {
        emit_line(cg, "sl_json_enc_decimal(v.l0, v.l1, v.l2, v.l3, v.l4, "
                      "v.scale, v.neg, out);");
        cg->indent--;
        emit_guardable_close(cg);
        return;
    }

    if (is_opt(t)) {
        char *inner = opt_inner(t);
        const char *innerfn = json_enc_fn(cg, inner, 0);
        char *arg = json_enc_arg(inner, "v.v");
        emit_line(cg, "if (!v.has) { sl_json_enc_null(out); return; }");
        emit_line(cg, "%s(%s, out);", innerfn, arg);
    } else if (is_arr(t)) {
        char *elem = arr_elem(t);
        const char *ect = ctype_of(cg, elem);
        const char *elemfn = json_enc_fn(cg, elem, 0);
        long long item_hint = json_enc_hint_w(cg, elem, 0) + 8;
        emit_line(cg, "sl_json_sb_reserve_items(out, v->len, %lld);",
                  item_hint);
        emit_line(cg, "sl_json_sb_append(out, \"[\");");
        emit_line(cg, "for (long long i = 0; i < v->len; i++) {");
        cg->indent++;
        emit_line(cg, "if (i) sl_json_sb_append(out, \",\");");
        emit_line(cg, "%s *ep = (%s *)sl_arr_at(v, i, sizeof(%s));", ect, ect,
                  ect);
        char *arg = json_enc_arg(elem, "*ep");
        emit_line(cg, "%s(%s, out);", elemfn, arg);
        cg->indent--;
        emit_line(cg, "}");
        emit_line(cg, "sl_json_sb_append(out, \"]\");");
    } else if (is_map(t)) {
        char *k, *v;
        map_kv(t, &k, &v);
        (void)k;
        const char *vct = ctype_of(cg, v);
        const char *valfn = json_enc_fn(cg, v, 0);
        long long item_hint = json_enc_hint_w(cg, v, 0) + 8;
        emit_line(cg, "sl_json_sb_reserve_items(out, v->count, %lld);",
                  item_hint);
        emit_line(cg, "sl_json_sb_append(out, \"{\");");
        /* order[i] is -1 where a key was deleted (sl_map). */
        emit_line(cg, "int sep = 0;");
        emit_line(cg, "for (long long i = 0; i < v->olen; i++) {");
        cg->indent++;
        emit_line(cg, "if (v->order[i] < 0) continue;");
        emit_line(cg, "if (sep++) sl_json_sb_append(out, \",\");");
        emit_line(cg, "sl_json_enc_str(sl_json_map_key_at(v, i), out);");
        emit_line(cg, "sl_json_sb_append(out, \":\");");
        emit_line(cg, "%s *vp = (%s *)sl_json_map_val_at(v, i);", vct, vct);
        char *arg = json_enc_arg(v, "*vp");
        emit_line(cg, "%s(%s, out);", valfn, arg);
        cg->indent--;
        emit_line(cg, "}");
        emit_line(cg, "sl_json_sb_append(out, \"}\");");
    } else if (is_enum(cg, t)) {
        char *m = mangle_enum(t);
        EnumDef *ed = enum_find_canon(cg, t);
        emit_line(cg,
                  "sl_json_enc_str(sl_enum_name((int32_t)v, %s_names, "
                  "%s_values, %d), out);",
                  m, m, ed->nvariants);
    } else {
        StructDef *sd = struct_find_canon(cg, t);
        emit_line(cg, "sl_json_sb_append(out, \"{\");");
        int has_active = 0;
        for (int i = 0; i < sd->nfields; i++)
            if (!json_is_skipped(sd, i)) {
                has_active = 1;
                break;
            }
        if (!has_active) {
            emit_line(cg, "(void)v;");
        } else {
            emit_line(cg, "int sep = 0;");
            for (int i = 0; i < sd->nfields; i++) {
                if (json_is_skipped(sd, i))
                    continue;
                const char *ft = sd->ftypes[i];
                const char *fname = sanitize_ident(sd->fields[i]);
                const char *wire = json_wire_name(sd, i);
                const char *ffn = json_enc_fn(cg, ft, 0);
                char *val = xasprintf("v%s%s", json_field_sel(sd), fname);
                char *arg = json_enc_arg(ft, val);
                if (json_is_omitted(sd, i)) {
                    emit_line(cg, "if (%s) {", json_omit_cond(ft, val));
                    cg->indent++;
                }
                emit_line(cg, "if (sep++) sl_json_sb_append(out, \",\");");
                emit_line(cg, "sl_json_enc_str(\"%s\", out);", wire);
                emit_line(cg, "sl_json_sb_append(out, \":\");");
                emit_line(cg, "%s(%s, out);", ffn, arg);
                if (json_is_omitted(sd, i)) {
                    cg->indent--;
                    emit_line(cg, "}");
                }
            }
        }
        emit_line(cg, "sl_json_sb_append(out, \"}\");");
    }

    cg->indent--;
    emit_guardable_close(cg);
}

void emit_json_runtime(CG *cg) {
    if (!cg->want_json)
        return;
    emit_runtime_file(cg, "sl_json.c");
}

void emit_json_codecs(CG *cg) {
    if (!cg->want_json || !cg->json.count)
        return;
    const char *vis = cg->split_emit_mode == 3 ? "extern " : "static ";
    StrBuf *prev = cg_use_hdr(cg);
    for (int i = 0; i < cg->json.count; i++) {
        JsonInst *it = &cg->json.items[i];
        const char *ct = ctype_of(cg, it->slang_type);
        if (it->dec_name) {
            emit_line(cg, "%sbool %s(sl_json_val *v, %s *out, char **err);",
                      vis, it->dec_name, ct);
            emit_line(cg, "%sbool %s(sl_jparser *p, %s *out);",
                      vis, json_fast_dec_fn(cg, it->slang_type), ct);
        }
        if (it->enc_name)
            emit_line(cg, "%svoid %s(%s v, sl_json_sb *out);",
                      vis, it->enc_name, ct);
    }
    emit_line(cg, "");
    cg->out = prev;
    for (int i = 0; i < cg->json.count; i++) {
        JsonInst *it = &cg->json.items[i];
        dev_unit_maybe_flush(cg, cg->dev_unit_target);
        if (it->dec_name) {
            emit_json_dec_body(cg, it);
            emit_json_fast_body(cg, it);
        }
        if (it->enc_name)
            emit_json_enc_body(cg, it);
    }
}

/* Exposed for expr.c/infer.c's json.decode/json.encode call handling. */
char *json_enc_call_arg(const char *t, const char *val) {
    return json_enc_arg(t, val);
}

/* ------------------------------------------------------------------ */
/* json.decode / json.encode call sites                                */
/* ------------------------------------------------------------------ */

const char *json_call_infer(CG *cg, const char *fname, Expr *e) {
    cg->want_json = 1;
    int n = e->as.call.nargs;
    if (!strcmp(fname, "decode")) {
        if (n != 1)
            cg_error(e->line, "json.decode() takes exactly one argument");
        const char *at = infer_type(cg, e->as.call.args[0]);
        if (!is_str(at) && !is_bytes(at))
            cg_error(e->line,
                     "json.decode() expects a str or bytes argument (got "
                     "%s)",
                     at);
        if (!cg->expect || !is_result(cg->expect))
            cg_error(e->line,
                     "cannot infer the type of 'json.decode()'; annotate "
                     "the binding, e.g. let x: result[Person, str] = "
                     "json.decode(body)");
        char *tv, *tev;
        result_te(cg->expect, &tv, &tev);
        if (!is_str(tev))
            cg_error(e->line,
                     "json.decode()'s error type must be str (got "
                     "result[%s, %s])",
                     tv, tev);
        json_dec_fn(cg, tv, e->line);
        return cg->expect;
    }
    if (!strcmp(fname, "encode")) {
        if (n != 1)
            cg_error(e->line, "json.encode() takes exactly one argument");
        const char *at = infer_type(cg, e->as.call.args[0]);
        json_enc_fn(cg, at, e->line);
        return "str";
    }
    cg_error(e->line, "package 'json' has no function '%s'", fname);
    return NULL; /* unreachable */
}

char *json_call_gen(CG *cg, const char *fname, Expr *e) {
    if (!strcmp(fname, "decode")) {
        char *tv, *tev;
        result_te(cg->expect, &tv, &tev);
        const char *resname = res_cname(cg, tv, tev);
        const char *restrace =
            (type_has_gc_roots(cg, tv) || type_has_gc_roots(cg, tev))
                ? xasprintf("sl_gc_trace_%s", resname)
                : "NULL";
        const char *decfn = json_dec_fn(cg, tv, e->line);
        const char *fct = ctype_of(cg, tv);
        const char *at = infer_type(cg, e->as.call.args[0]);
        char *argexpr = gen_expr(cg, e->as.call.args[0]);
        /* Bind the argument's VALUE once, via the same sequence_one/
         * ambient-root mechanism gen_call's own arguments use, rather
         * than embedding argexpr's text twice (once as-is, once inside
         * strlen(...) for the str case). A non-trivial argument --
         * json.decode(snake_keys(body)), not a pre-bound local -- is
         * an allocating expression with its OWN nested safepoint
         * bracket; embedding it twice ran that bracket twice, and the
         * FIRST call's result was unrooted (its own bracket had
         * already exited) by the time the SECOND call's bracket did
         * its own safepoint check-in -- a GC landing there could sweep
         * the first result before sl_json_parse below ever read it.
         * Reproduced directly: concurrent load against a route
         * decoding a generic-typed body intermittently answered a
         * validation error, "unexpected character '?' (at byte 0)" --
         * a stale/reused byte where the real first character of a
         * once-valid, already-freed string used to be. */
        StrBuf prelude;
        sb_init(&prelude);
        int ambient_mark = cg->ambient_count;
        int seq_id = cg->tmp_id++;
        char *name = sequence_one(cg, seq_id, 0, ctype_of(cg, at), at,
                                  argexpr, e->as.call.args[0], &prelude);
        char *data, *len;
        if (is_bytes(at)) {
            data = xasprintf("(const char *)(%s)->ptr", name);
            len = xasprintf("(%s)->len", name);
        } else {
            data = xasprintf("(%s)", name);
            len = xasprintf("(long long)strlen(%s)", name);
        }
        /* The direct decoder first. Only when it declines does the input
         * go through the tree, whose decoder then names the error (or, if
         * the direct one was merely stricter, decodes it). The result is
         * allocated last, after the value it holds. */
        /* A recursive target type's decoders recurse once per level of
         * the input, in C, which never grows the stack: reserve for the
         * input's depth first, here at the call site where growth is
         * safe. Every other type decodes in constant stack and pays
         * nothing (json_level_bytes). */
        int level_bytes = json_decode_stack_bytes(cg, tv);
        char *reserve = level_bytes
            ? xasprintf("sl_json_stack_for(_sl_js, _sl_jn, %d); ", level_bytes)
            : "";
        char *inner = xasprintf(
            "({ const char *_sl_js = %s; long long _sl_jn = %s; %s"
            "sl_jparser _sl_jp = { _sl_js, _sl_jn, 0, 0, NULL }; "
            "%s _sl_jout = %s; char *_sl_jerr = NULL; "
            "bool _sl_jfast = %s(&_sl_jp, &_sl_jout); "
            "bool _sl_jok = _sl_jfast && sl_jd_end(&_sl_jp); "
            /* decoded, but trailing input rejected it: the tree decoder
               decodes again into _sl_jout, so this value is nobody's */
            "if (_sl_jfast && !_sl_jok) { %smemset(&_sl_jout, 0, sizeof _sl_jout); } "
            /* the direct decoder's own error is never the one reported:
               the tree decoder names it again */
            "sl_jd_done(&_sl_jp); "
            "if (!_sl_jok) { sl_json_val *_sl_jv = sl_json_parse(_sl_js, "
            "_sl_jn, &_sl_jerr); if (_sl_jv) _sl_jok = %s(_sl_jv, &_sl_jout, "
            "&_sl_jerr); sl_json_tree_free(_sl_jv); } "
            "%s _sl_jres = _sl_jok ? (%s){ .ok = true, .v = _sl_jout } "
            ": (%s){ .ok = false, .e = _sl_jerr }; %s_sl_jres; })",
            data, len, reserve, fct, json_zero_init(cg, tv),
            json_fast_dec_fn(cg, tv),
            rc_val_op_str(cg, "_sl_jout", tv, 0),
            decfn, resname, resname, resname,
            /* A temporary input (json.decode(strings.slice(..))) is only
               read: decoded values are copies. It leaked once per call. */
            rc_tmp_release(cg, e->as.call.args[0], at, name));
        (void)restrace;
        /* Tier 10: json.decode allocates (the result[T,E] wrapper,
         * plus whatever the monomorphized decoder itself
         * allocates) -- a real safepoint, same as any other call
         * liveness.c computes e->live_set for. Single argument, no
         * sibling to protect against (the sequence_one binding above
         * is about protecting THIS argument's own value across the
         * call, not about ordering against a second argument). */
        char *result = wrap_safepoint(cg, e, resname,
                                      prelude.data, inner);
        /* Pop the ambient root sequence_one may have pushed: it must
         * not leak into whatever safepoint-wrapped code gets emitted
         * next, which does not declare (and would not find in scope)
         * this call's own C temp. */
        cg->ambient_count = ambient_mark;
        return result;
    }
    /* encode */
    const char *at = infer_type(cg, e->as.call.args[0]);
    const char *encfn = json_enc_fn(cg, at, e->line);
    char *argexpr = gen_expr(cg, e->as.call.args[0]);
    char *arg = json_enc_arg(at, argexpr);
    /* Pre-size the builder past its 64-byte first climb when the static
     * type already names one (a QuoteResp skeleton is ~200 bytes). */
    long long hint = json_enc_hint(cg, at);
    char *pre = hint > 64 ? xasprintf("sl_json_sb_reserve(&_sl_jsb, %lld); ", hint)
                           : xstrdup("");
    /* A temporary (json.encode(T { .. })) is bound once and released
       after encoding: json.encode only reads it. */
    char *bind = xstrdup("");
    char *rel = rc_tmp_release(cg, e->as.call.args[0], at, "_sl_jea");
    if (rel[0]) {
        bind = xasprintf("%s _sl_jea = %s; ", ctype_of(cg, at), argexpr);
        arg = json_enc_arg(at, "_sl_jea");
    }
    char *inner = xasprintf(
        "({ %ssl_json_sb _sl_jsb; sl_json_sb_init(&_sl_jsb); %s%s(%s, "
        "&_sl_jsb); %s(const char *)(_sl_jsb.data ? _sl_jsb.data : \"\"); })",
        bind, pre, encfn, arg, rel);
    return wrap_safepoint(cg, e, ctype_of(cg, "str"), NULL, inner);
}
