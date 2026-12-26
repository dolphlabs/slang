/* `extern fn name(..) { .. }`: a slang function C can call by name.
 *
 * Each gets a C function of that name, here, which hands the call to
 * sl_rt_export (runtime/sl_callback.c) with its arguments copied into
 * slang values and its result copied out. In a program, a C file it links
 * calls it; with --lib, so does whoever loads the library, and
 * codegen_lib_header writes the header they include. */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE /* RTLD_NEXT */
#endif
#include "internal.h"
#include "../codegen.h"
#include "../diag.h"

#include <ctype.h>
#include <dlfcn.h>
#include <string.h>

static const char *g_lib; /* the library's name, or NULL: a program */

void codegen_set_lib(const char *name) { g_lib = name; }
const char *codegen_lib(void) { return g_lib; }

/* The statements main runs, none in a library: there they are package
 * constants, as in an imported package. */
Block *program_body(Package *p) {
    static Block none;
    return g_lib ? &none : p->prog->main_body;
}

typedef struct {
    Package *pkg;
    FuncDecl *f;
    FuncSig *sig;
    char *ok, *er; /* of a result[T, str] */
    char *cname;
    const char *why; /* why it may wait, or NULL */
} Export;

static Export *g_exp;
static int g_nexp;

static int has_str_or_bytes(const char *t) { return is_str(t) || is_bytes(t); }

static void check_value(CG *cg, FuncDecl *f, const char *t, const char *what) {
    if (has_str_or_bytes(t))
        return;
    if (is_opt(t) || is_arr(t) || is_map(t) || is_result(t))
        cg_error(f->line,
                 "extern fn '%s' is called from C, which has no %s for its "
                 "%s; use numbers, bool, str, bytes, rawptr or an extern "
                 "struct, or return a result[T, str] of one of those",
                 f->name, t, what);
    check_extern_type(cg, t, f->line, what);
}

void collect_exports(CG *cg, Package *pkgs, int npkgs) {
    g_exp = NULL;
    g_nexp = 0;
    for (int i = 0; i < npkgs; i++) {
        for (int j = 0; pkgs[i].prog && j < pkgs[i].prog->nfuncs; j++) {
            FuncDecl *f = pkgs[i].prog->funcs[j];
            if (!f->is_export)
                continue;
            diag_file = f->file;
            Export x = {&pkgs[i], f, NULL, NULL, NULL, NULL, NULL};
            const char *saved = cg->cur_pkg;
            cg->cur_pkg = pkgs[i].name;
            x.sig = sig_of_decl(cg, f);
            cg->cur_pkg = saved;
            if (!strcmp(f->name, "main") || !strncmp(f->name, "sl_", 3))
                cg_error(f->line, "extern fn '%s' cannot be exported to C: "
                                  "the name is taken", f->name);
            /* The C library slangc itself runs on is asked: a `read` or a
               `send` here would be what the runtime calls too. */
            if (dlsym(RTLD_NEXT, f->name))
                cg_error(f->line, "extern fn '%s' would replace C's own '%s' "
                                  "for the whole program; rename it, with a "
                                  "prefix for example: my_%s",
                         f->name, f->name, f->name);
            for (int k = 0; k < g_nexp; k++)
                if (!strcmp(g_exp[k].f->name, f->name))
                    cg_error(f->line, "extern fn '%s' is defined twice; C has "
                                      "one name for both", f->name);
            for (int k = 0; k < f->nparams; k++)
                check_value(cg, f, x.sig->param_slang[k], "parameter");
            const char *r = x.sig->ret_slang;
            if (r && is_result(r)) {
                result_te(r, &x.ok, &x.er);
                if (!is_str(x.er))
                    cg_error(f->line,
                             "extern fn '%s' is called from C, which gets an "
                             "error as text: return result[%s, str]",
                             f->name, x.ok);
                r = x.ok;
            }
            if (r)
                check_value(cg, f, r, "return");
            x.cname = xasprintf("sl_exp_%s", f->name);
            g_exp = (Export *)xrealloc(g_exp, (size_t)(g_nexp + 1) *
                                                  sizeof(Export));
            g_exp[g_nexp++] = x;
        }
    }
    cg->nexports = g_nexp;
    if (g_lib && !g_nexp)
        cg_error(1, "a library needs a function C can call: write 'extern fn "
                    "name(..) { .. }'");
}

void check_exports(CG *cg) {
    for (int i = 0; i < g_nexp; i++)
        g_exp[i].why = fn_may_wait(cg, g_exp[i].sig);
}

/* ---- What C sees --------------------------------------------------------- */

/* One parameter or field declaration. Used by the C file with ct = ctype_of,
 * and by the header with ct = header_type. */
typedef const char *(*TypeFn)(CG *, const char *);

static const char *own_type(CG *cg, const char *t) { return ctype_of(cg, t); }

static void add_param(StrBuf *b, const char *p) {
    if (b->len)
        sb_append(b, ", ");
    sb_append(b, p);
}

static char *c_name(const char *n) { return sanitize_ident(n); }

/* The C signature: bytes are a pointer and a length, and a result's value
 * and error come back through pointers. */
static char *c_params(CG *cg, Export *x, TypeFn ct) {
    StrBuf b;
    sb_init(&b);
    for (int i = 0; i < x->f->nparams; i++) {
        const char *t = x->sig->param_slang[i];
        const char *n = c_name(x->f->params[i]);
        if (is_bytes(t)) {
            add_param(&b, xasprintf("const uint8_t *%s", n));
            add_param(&b, xasprintf("size_t %s_len", n));
        } else if (is_str(t)) {
            add_param(&b, xasprintf("const char *%s", n));
        } else {
            add_param(&b, xasprintf("%s %s", ct(cg, t), n));
        }
    }
    const char *r = x->ok ? x->ok : x->sig->ret_slang;
    if (x->ok)
        add_param(&b, is_bytes(r) ? xstrdup("uint8_t **out")
                      : is_str(r) ? xstrdup("char **out")
                                  : xasprintf("%s *out", ct(cg, r)));
    if (r && is_bytes(r))
        add_param(&b, "size_t *out_len");
    if (x->ok)
        add_param(&b, "char **err");
    return b.len ? b.data : xstrdup("void");
}

static const char *c_ret(CG *cg, Export *x, TypeFn ct) {
    const char *r = x->sig->ret_slang;
    if (x->ok)
        return "int";
    return !r ? "void" : is_bytes(r) ? "uint8_t *" : is_str(r) ? "char *"
                                                               : ct(cg, r);
}

/* ---- The C functions ----------------------------------------------------- */

static void emit_export(CG *cg, Export *x) {
    FuncDecl *f = x->f;
    FuncSig *sig = x->sig;
    const char *n = x->cname;
    const char *val = x->ok ? x->ok : sig->ret_slang;

    emit_line(cg, "typedef struct {");
    for (int i = 0; i < f->nparams; i++) {
        const char *t = sig->param_slang[i];
        if (is_bytes(t))
            emit_line(cg, "    const uint8_t *a%d; size_t n%d; sl_bytes *v%d;", i, i, i);
        else if (is_str(t))
            emit_line(cg, "    const char *a%d; const char *v%d;", i, i);
        else
            emit_line(cg, "    %s a%d;", ctype_of(cg, t), i);
    }
    if (val && has_str_or_bytes(val))
        emit_line(cg, "    void *ret; size_t ret_len;");
    else if (val)
        emit_line(cg, "    %s ret;", ctype_of(cg, val));
    emit_line(cg, "    char *err;");
    emit_line(cg, "} %s_a;", n);

    /* on the task: arguments in, the call, the result out */
    StrBuf args;
    sb_init(&args);
    emit_line(cg, "static void %s_b(void *_p) {", n);
    emit_line(cg, "    %s_a *_a = (%s_a *)_p;", n, n);
    emit_line(cg, "    (void)_a;");
    for (int i = 0; i < f->nparams; i++) {
        const char *t = sig->param_slang[i];
        const char *at = src_loc_literal(f->file ? f->file : x->pkg->name, f->line);
        char *null = c_string_literal(xasprintf(
            "%s: '%s' is NULL", f->name, f->params[i]));
        if (is_str(t)) {
            emit_line(cg, "    if (!_a->a%d) sl_rt_panic(%s, %s);", i, null, at);
            emit_line(cg, "    _a->v%d = sl_strdup(_a->a%d);", i, i);
        } else if (is_bytes(t)) {
            emit_line(cg, "    if (!_a->a%d && _a->n%d) sl_rt_panic(%s, %s);",
                      i, i, null, at);
            emit_line(cg, "    _a->v%d = sl_bytes_new(_a->a%d ? _a->a%d : "
                          "(const uint8_t *)\"\", (long long)_a->n%d);",
                      i, i, i, i);
        }
        add_param(&args, xasprintf("_a->%c%d", has_str_or_bytes(t) ? 'v' : 'a', i));
    }
    char *call = xasprintf("%s(%s)", mangle_sig(sig), args.len ? args.data : "");
    if (!val) {
        emit_line(cg, "    %s;", call);
    } else {
        emit_line(cg, "    %s _r = %s;", ctype_of(cg, sig->ret_slang), call);
        const char *v = "_r";
        if (x->ok) {
            emit_line(cg, "    if (!_r.ok) {");
            emit_line(cg, "        _a->err = sl_export_str(_r.e);");
            emit_line(cg, "        sl_release_str((void *)_r.e);");
            emit_line(cg, "        return;");
            emit_line(cg, "    }");
            v = "_r.v";
        }
        if (is_str(val)) {
            emit_line(cg, "    _a->ret = sl_export_str(%s);", v);
            emit_line(cg, "    sl_release_str((void *)%s);", v);
        } else if (is_bytes(val)) {
            emit_line(cg, "    _a->ret = sl_export_bytes(%s, &_a->ret_len);", v);
            emit_line(cg, "    sl_release((void *)%s);", v);
        } else {
            emit_line(cg, "    _a->ret = %s;", v);
        }
    }
    emit_line(cg, "}");

    /* after it, a panic included */
    emit_line(cg, "static void %s_f(void *_p) {", n);
    emit_line(cg, "    %s_a *_a = (%s_a *)_p;", n, n);
    emit_line(cg, "    (void)_a;");
    for (int i = 0; i < f->nparams; i++) {
        const char *t = sig->param_slang[i];
        if (is_str(t))
            emit_line(cg, "    if (_a->v%d) sl_release_str((void *)_a->v%d);", i, i);
        else if (is_bytes(t))
            emit_line(cg, "    if (_a->v%d) sl_release((void *)_a->v%d);", i, i);
    }
    emit_line(cg, "}");

    const char *ret = c_ret(cg, x, own_type);
    char *params = c_params(cg, x, own_type);
    /* under a name of its own, as an extern fn is declared (gen_prototypes) */
    emit_line(cg, "__attribute__((visibility(\"default\"), used)) %s %s(%s) "
                  "__asm__(SL_X_SYM(\"%s\"));", ret, n, params, f->name);
    emit_line(cg, "%s %s(%s) {", ret, n, params);
    emit_line(cg, "    %s_a _a;", n);
    emit_line(cg, "    memset(&_a, 0, sizeof _a);");
    for (int i = 0; i < f->nparams; i++) {
        const char *p = c_name(f->params[i]);
        emit_line(cg, "    _a.a%d = %s;", i, p);
        if (is_bytes(sig->param_slang[i]))
            emit_line(cg, "    _a.n%d = %s_len;", i, p);
    }
    const char *why = "NULL";
    if (x->why)
        why = c_string_literal(xasprintf(
            "'%s' may wait, but C called it on a slang worker: it %s; declare "
            "the extern fn that called it as 'blocking extern fn'",
            f->name, x->why));
    emit_line(cg, "    char *_fail = sl_rt_export(%s_b, %s_f, &_a, %s);", n, n, why);
    if (!x->ok) {
        emit_line(cg, "    if (_fail) sl_export_die(\"%s\", _fail);", f->name);
        if (val && is_bytes(val))
            emit_line(cg, "    if (out_len) *out_len = _a.ret_len;");
        if (val)
            emit_line(cg, "    return %s_a.ret;",
                      is_str(val) ? "(char *)" : is_bytes(val) ? "(uint8_t *)" : "");
    } else {
        emit_line(cg, "    if (!_fail) _fail = _a.err;");
        emit_line(cg, "    if (err) *err = _fail; else free(_fail);");
        emit_line(cg, "    if (_fail) return 1;");
        if (has_str_or_bytes(val))
            emit_line(cg, "    if (out) *out = _a.ret; else free(_a.ret);");
        else
            emit_line(cg, "    if (out) *out = _a.ret;");
        if (is_bytes(val))
            emit_line(cg, "    if (out_len) *out_len = _a.ret_len;");
        emit_line(cg, "    return 0;");
    }
    emit_line(cg, "}");
    emit_line(cg, "");
}

void emit_exports(CG *cg) {
    for (int i = 0; i < g_nexp; i++)
        emit_export(cg, &g_exp[i]);
    if (!g_lib)
        return;
    const char *dflt = "__attribute__((visibility(\"default\"), used))";
    emit_line(cg, "%s void %s_free(void *p) { free(p); }", dflt, g_lib);
    emit_line(cg, "%s void %s_stop(void) { sl_lib_stop(); }", dflt, g_lib);
    emit_line(cg, "");
}

/* ---- The header ---------------------------------------------------------- */

typedef struct {
    StrBuf types;
    char **done; /* extern structs and function types already written */
    int ndone;
} Header;
static Header hd;

static const char *header_type(CG *cg, const char *t);

static int header_done(const char *t) {
    for (int i = 0; i < hd.ndone; i++)
        if (!strcmp(hd.done[i], t))
            return i + 1;
    return 0;
}

static int header_add(const char *t) {
    hd.done = (char **)xrealloc(hd.done, (size_t)(hd.ndone + 1) * sizeof(char *));
    hd.done[hd.ndone++] = xstrdup(t);
    return hd.ndone;
}

static void header_struct(CG *cg, StructDef *sd) {
    if (header_done(sd->canonical))
        return;
    for (int i = 0; i < hd.ndone; i++) {
        StructDef *o = struct_find_canon(cg, hd.done[i]);
        if (o && !strcmp(o->name, sd->name))
            cg_error(sd->line, "'%s' and '%s' would both be '%s' in the C "
                               "header; rename one", o->canonical,
                     sd->canonical, sd->name);
    }
    header_add(sd->canonical);
    /* declared first, for a struct that points to itself */
    sb_append(&hd.types, xasprintf("typedef struct %s %s;\n", sd->name, sd->name));
    StrBuf b;
    sb_init(&b);
    sb_append(&b, xasprintf("struct %s {\n", sd->name));
    for (int i = 0; i < sd->nfields; i++) {
        const char *t = sd->ftypes[i];
        StrBuf dims;
        sb_init(&dims);
        while (is_fixed(t)) {
            long long n;
            t = fixed_parts(t, &n);
            sb_append(&dims, xasprintf("[%lld]", n));
        }
        sb_append(&b, xasprintf("    %s %s%s;\n", header_type(cg, t),
                                c_name(sd->fields[i]),
                                dims.len ? dims.data : ""));
    }
    sb_append(&b, "};\n\n");
    sb_append(&hd.types, b.data);
}

static const char *header_type(CG *cg, const char *t) {
    static const char *const NUMS[][2] = {
        {"int", "int64_t"},  {"i8", "int8_t"},    {"i16", "int16_t"},
        {"i32", "int32_t"},  {"i64", "int64_t"},  {"u8", "uint8_t"},
        {"u16", "uint16_t"}, {"u32", "uint32_t"}, {"u64", "uint64_t"},
        {"float", "double"}, {"f32", "float"},    {"bool", "bool"},
        {"rawptr", "void *"},
    };
    for (size_t i = 0; i < sizeof NUMS / sizeof NUMS[0]; i++)
        if (!strcmp(t, NUMS[i][0]))
            return NUMS[i][1];
    char *inner;
    if (type_wrap(t, &inner) == TW_PTR)
        return xasprintf("%s *", header_type(cg, inner));
    if (is_cfn(t)) {
        int id = header_done(t);
        if (!id) {
            char **ps, *r;
            int np = fn_parts(t, &ps, &r);
            StrBuf b;
            sb_init(&b);
            for (int i = 0; i < np; i++)
                add_param(&b, header_type(cg, ps[i]));
            const char *rt = r ? header_type(cg, r) : "void";
            id = header_add(t);
            sb_append(&hd.types, xasprintf("typedef %s (*%s_fn%d)(%s);\n\n", rt,
                                           g_lib, id, b.len ? b.data : "void"));
        }
        return xasprintf("%s_fn%d", g_lib, id);
    }
    StructDef *sd = struct_find_canon(cg, t);
    if (sd) {
        header_struct(cg, sd);
        return sd->name;
    }
    return ctype_of(cg, t); /* duration and the like: a 64-bit number */
}

static char *g_header;
const char *codegen_lib_header(void) { return g_header; }

void lib_header(CG *cg) {
    StrBuf fns, out;
    sb_init(&fns);
    sb_init(&out);
    memset(&hd, 0, sizeof hd);
    sb_init(&hd.types);
    for (int i = 0; i < g_nexp; i++) {
        Export *x = &g_exp[i];
        const char *ret = c_ret(cg, x, header_type);
        size_t n = strlen(ret);
        sb_append(&fns, xasprintf("%s%s%s(%s);\n", ret,
                                  ret[n - 1] == '*' ? "" : " ", x->f->name,
                                  c_params(cg, x, header_type)));
    }
    char *guard = xasprintf("%s_H", g_lib);
    for (char *p = guard; *p; p++)
        *p = (char)toupper((unsigned char)*p);
    sb_append(&out, xasprintf(
        "/* %s: written by slangc --lib; changes here are lost.\n"
        " *\n"
        " * A function that returns int gives 0, and its value in *out; or 1,\n"
        " * and what went wrong in *err. Either pointer may be NULL.\n"
        " * Strings and buffers it hands back are the caller's: free them\n"
        " * with %s_free. Any thread may call. */\n"
        "#ifndef %s\n#define %s\n\n"
        "#include <stdbool.h>\n#include <stddef.h>\n#include <stdint.h>\n\n"
        "#ifdef __cplusplus\nextern \"C\" {\n#endif\n\n",
        g_lib, g_lib, guard, guard));
    if (hd.types.len)
        sb_append(&out, hd.types.data);
    sb_append(&out, fns.data);
    sb_append(&out, xasprintf(
        "\nvoid %s_free(void *p);\n"
        "/* Waits for running calls, then ends the library's threads. A later\n"
        " * call fails. */\n"
        "void %s_stop(void);\n\n"
        "#ifdef __cplusplus\n}\n#endif\n#endif\n", g_lib, g_lib));
    g_header = out.data;
}
