/* Type checking and code for calls into the 'c' package; the C they call
 * is runtime/sl_c.c. */

#include "../internal.h"
#include "pkg_c.h"

/* name, arguments, and its signature as `slangc doc c` prints it */
static const struct {
    const char *name;
    int nargs;
    const char *sig;
} C_FNS[] = {
    {"zero", 0, "zero() -> T   (let t: Timeval = c.zero();)"},
    {"alloc", 0, "alloc() -> ptr[T]   (let p: ptr[Timeval] = c.alloc();)"},
    {"size_of", 1, "size_of(value: T) -> int"},
    {"str", 1, "str(p: rawptr) -> opt[str]"},
    {"take_str", 1, "take_str(p: rawptr) -> opt[str]"},
    {"bytes", 2, "bytes(p: rawptr, n: int) -> bytes"},
    {"free", 1, "free(p: rawptr)"},
    {"hold", 1, "hold(value: T) -> rawptr"},
    {"get", 1, "get(handle: rawptr) -> T   (let r: Rows = c.get(ctx);)"},
    {"drop", 1, "drop(handle: rawptr)"},
};
#define N_C_FNS ((int)(sizeof(C_FNS) / sizeof(C_FNS[0])))

const char *c_fn_doc(int i) { return i < N_C_FNS ? C_FNS[i].sig : NULL; }

/* A pointer C handed over, or `&mut` of something C filled in. Not a
 * shared borrow, and not a pointer to a counted value. */
static int is_c_pointer(CG *cg, const char *t) {
    char *inner;
    TypeWrap w = type_wrap(t, &inner);
    if (is_rawptr(t) || w == TW_PTR || w == TW_RAW || w == TW_RAWMUT)
        return 1;
    if (w != TW_REFMUT)
        return 0;
    StructDef *sd = struct_find_canon(cg, inner);
    return is_fixed(inner) || is_num(inner) || (sd && sd->is_extern);
}

/* T of c.zero() or c.alloc(): what the context expects, kept on the node
 * because later passes ask again without one. */
static const char *type_from_context(CG *cg, const char *fname, Expr *e) {
    int alloc = !strcmp(fname, "alloc");
    const char *t = cg->expect ? cg->expect : e->inf_ty;
    if (!t)
        cg_error(e->line, "cannot tell the type of 'c.%s()'; annotate the "
                          "binding, e.g. let %s = c.%s()",
                 fname, alloc ? "p: ptr[Timeval]" : "t: Timeval", fname);
    char *inner;
    const char *of = t;
    if (alloc) {
        if (type_wrap(t, &inner) != TW_PTR)
            cg_error(e->line, "c.alloc() gives a ptr[T], but %s is expected "
                              "here", t);
        of = inner;
    }
    StructDef *sd = struct_find_canon(cg, of);
    int ok = sd && sd->is_extern;
    if (alloc)
        ok = ok || is_num(of) || is_rawptr(of) || !strcmp(of, "bool");
    if (!ok)
        cg_error(e->line, "c.%s() makes %s, but %s is expected here", fname,
                 alloc ? "a pointer to an extern struct, number, bool or rawptr"
                       : "an extern struct",
                 t);
    return t;
}

/* T of c.get(h). A handle keeps a counted value alive. */
static const char *held_type(CG *cg, const char *fname, const char *t,
                             int line) {
    char *inner;
    StructDef *sd = struct_find_canon(cg, t);
    if (type_wrap(t, &inner) == TW_NONE && type_is_rc_managed(cg, t))
        return t;
    if (sd && !sd->is_extern)
        cg_error(line, "c.%s works on values slang counts, and %s is copied; "
                       "declare it 'gc struct %s'", fname, t, sd->name);
    cg_error(line, "c.%s works on a gc struct, list, map, channel, str or "
                   "bytes (got %s)", fname, t);
    return NULL;
}

const char *c_call_infer(CG *cg, const char *fname, Expr *e) {
    const char *names[N_C_FNS];
    int f = -1;
    for (int i = 0; i < N_C_FNS; i++) {
        names[i] = C_FNS[i].name;
        if (!strcmp(fname, names[i]))
            f = i;
    }
    if (f < 0)
        cg_error(e->line, "package 'c' has no function '%s'%s", fname,
                 did_you_mean(fname, names, N_C_FNS));
    if (e->as.call.nargs != C_FNS[f].nargs)
        cg_error(e->line, "function 'c.%s' expects %d argument(s), got %d",
                 fname, C_FNS[f].nargs, e->as.call.nargs);
    if (!strcmp(fname, "zero") || !strcmp(fname, "alloc"))
        return type_from_context(cg, fname, e);

    if (!strcmp(fname, "get")) {
        const char *t = cg->expect ? cg->expect : e->inf_ty;
        if (!t)
            cg_error(e->line, "cannot tell the type of 'c.get()'; annotate "
                              "the binding, e.g. let rows: Rows = c.get(ctx)");
        const char *ht = infer_type(cg, e->as.call.args[0]);
        if (!is_rawptr(ht))
            cg_error(e->line, "c.get takes the rawptr c.hold returned (got "
                              "%s)", ht);
        return held_type(cg, fname, t, e->line);
    }

    const char *saved = cg->expect;
    cg->expect = NULL;
    const char *at = infer_type(cg, e->as.call.args[0]);
    const char *nt =
        C_FNS[f].nargs > 1 ? infer_type(cg, e->as.call.args[1]) : NULL;
    cg->expect = saved;
    if (nt && !is_int(nt))
        cg_error(e->line, "c.%s argument 2 must be an integer (got %s)", fname,
                 nt);
    char *inner;
    if (!strcmp(fname, "size_of")) {
        StructDef *sd = struct_find_canon(cg, at);
        if (!is_fixed(at) && !is_num(at) && strcmp(at, "bool") &&
            !(sd && sd->is_extern))
            cg_error(e->line, "c.size_of takes an extern struct, a fixed "
                              "array, a number or a bool (got %s)", at);
        return "int";
    }
    if (!strcmp(fname, "hold")) {
        held_type(cg, fname, at, e->line);
        return "rawptr";
    }
    if (!strcmp(fname, "drop")) {
        if (!is_rawptr(at))
            cg_error(e->line, "c.drop takes the rawptr c.hold returned (got "
                              "%s)", at);
        return NULL;
    }
    if (!is_c_pointer(cg, at))
        cg_error(e->line,
                 "c.%s argument 1 must be a rawptr or ptr[T], or &mut of an "
                 "extern struct's field (got %s)",
                 fname, at);
    if (!strcmp(fname, "free")) {
        if (type_wrap(at, &inner) == TW_REFMUT)
            cg_error(e->line, "c.free takes memory C allocated, not a "
                              "borrow (got %s)", at);
        return NULL;
    }
    return !strcmp(fname, "bytes") ? "bytes" : "opt[str]";
}

char *c_call_gen(CG *cg, const char *fname, Expr *e) {
    const char *rt = infer_type(cg, e);
    if (!strcmp(fname, "zero"))
        return xasprintf("({ %s _sl_z; memset(&_sl_z, 0, sizeof _sl_z); _sl_z; })",
                         ctype_of(cg, rt));
    char *inner;
    if (!strcmp(fname, "alloc")) {
        type_wrap(rt, &inner);
        return xasprintf("((%s)sl_c_alloc(sizeof(%s), %s))", ctype_of(cg, rt),
                         ctype_of(cg, inner), panic_at(cg, e->line));
    }
    const char *at = infer_type(cg, e->as.call.args[0]);
    if (!strcmp(fname, "size_of"))
        return xasprintf("((long long)sizeof(%s))", ctype_of(cg, at));

    if (!strcmp(fname, "hold")) {
        /* given to other threads, as a value sent on a channel is */
        char *v = xasprintf("_sl_hv%d", cg->tmp_id++);
        char *a = gen_expr(cg, e->as.call.args[0]);
        return xasprintf("({ %s %s = %s; %s%ssl_c_hold((void *)%s, \"%s\", %d); })",
                         ctype_of(cg, at), v, a, rc_publish(cg, at, v),
                         rc_store_retain(cg, at, v,
                                         expr_is_rc_fresh(cg, e->as.call.args[0])),
                         v, at, is_str(at));
    }
    if (!strcmp(fname, "get"))
        return xasprintf("((%s)sl_c_get(%s, \"%s\", %s))", ctype_of(cg, rt),
                         gen_expr(cg, e->as.call.args[0]), rt,
                         panic_at(cg, e->line));
    if (!strcmp(fname, "drop"))
        return xasprintf("sl_c_drop(%s, %s)", gen_expr(cg, e->as.call.args[0]),
                         panic_at(cg, e->line));

    StrBuf pre;
    sb_init(&pre);
    int id = cg->tmp_id++;
    char *p = gen_expr(cg, e->as.call.args[0]);
    p = sequence_one(id, 0, ctype_of(cg, at), p, &pre);
    char *n = NULL;
    if (e->as.call.nargs > 1) {
        n = xasprintf("(long long)(%s)", gen_expr(cg, e->as.call.args[1]));
        n = sequence_one(id, 1, "long long", n, &pre);
    }
    char *out;
    if (!strcmp(fname, "bytes")) {
        out = xasprintf("sl_c_bytes((const void *)%s, %s, %s)", p, n,
                        panic_at(cg, e->line));
    } else if (!strcmp(fname, "free")) {
        out = xasprintf("sl_c_free((void *)%s)", p);
    } else {
        /* a char array in a struct ends at its length even with no NUL */
        long long max = -1;
        TypeWrap w = type_wrap(at, &inner);
        if (w == TW_REFMUT && is_fixed(inner)) {
            char *el = fixed_parts(inner, &max);
            if (strcmp(el, "u8") && strcmp(el, "i8"))
                cg_error(e->line, "c.%s reads chars: the array must be of u8 "
                                  "or i8 (got %s)", fname, inner);
        }
        int take = !strcmp(fname, "take_str");
        if (take && w == TW_REFMUT)
            cg_error(e->line, "c.take_str frees what it reads; read a "
                              "struct's own field with c.str");
        out = xasprintf(
            "({ const char *_sl_cs%d = %s(%s, %lld); "
            "(%s){ .has = _sl_cs%d != NULL, .v = _sl_cs%d }; })",
            id, take ? "sl_c_take_str" : "sl_c_str",
            xasprintf("(%s)%s", take ? "void *" : "const void *", p), max,
            ctype_of(cg, "opt[str]"), id, id);
    }
    return with_prelude(pre.data, out);
}
