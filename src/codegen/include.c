/* `include "x.h"`: checks what a file declares extern against the header.
 *
 * The header's declarations say what is a pointer, a number or a struct, and
 * the C compiler how large each is and where a field is (../cheader.h). A
 * slang extern declaration is a promise about C that nothing else checks: a
 * wrong one reads another field, or half a number.
 *
 * check() runs twice over the same declarations: first only to note what to
 * ask the compiler, then with the answers. */
#include "internal.h"
#include "../cheader.h"
#include "../diag.h"

#include <string.h>

typedef struct {
    CG *cg;
    CHeader *h;
    CFacts f;
    const char *file; /* the .sl file */
    const char *names; /* its headers, for a message */
} K;

static CType *resolve(K *k, CType *c) { return ctype_resolve(k->h, c); }

/* One question as a named one, so both passes ask the same. */
static unsigned long long size_of(K *k, CType *c) {
    return cfact(&k->f, xasprintf("sizeof(%s)", ctype_text(k->h, c, "")));
}

static int is_float_name(const char *n) {
    return !strcmp(n, "float") || !strcmp(n, "double");
}

/* A C integer type or an enum. */
static int is_c_int(CType *c) {
    static const char *const ints[] = {
        "char", "signed char", "unsigned char", "short", "unsigned short",
        "int", "unsigned int", "long", "unsigned long", "long long",
        "unsigned long long", NULL};
    if (c->kind != CT_NAME)
        return 0;
    if (!strncmp(c->name, "enum ", 5))
        return 1;
    for (int i = 0; ints[i]; i++)
        if (!strcmp(c->name, ints[i]))
            return 1;
    return 0;
}

static int is_c_void(CType *c) {
    return c->kind == CT_NAME && !strcmp(c->name, "void");
}

static int is_record(CType *c) {
    return c->kind == CT_NAME && (!strncmp(c->name, "struct ", 7) ||
                                  !strncmp(c->name, "union ", 6));
}

static const char *int_name(unsigned long long size, int sgn) {
    switch (size) {
    case 1: return sgn ? "i8" : "u8";
    case 2: return sgn ? "i16" : "u16";
    case 4: return sgn ? "i32" : "u32";
    default: return sgn ? "i64" : "u64";
    }
}

/* The size of a slang number, and whether it is signed. */
static int num_size(const char *t, int *sgn) {
    *sgn = t[0] != 'u';
    if (!strcmp(t, "int") || !strcmp(t, "float"))
        return 8;
    return atoi(t + 1) / 8;
}

/* What slang calls the C type, for a message. */
static const char *slang_name(K *k, CType *c) {
    CType *r = resolve(k, c);
    if (r->kind == CT_PTR) {
        CType *to = resolve(k, r->of);
        if (to->kind == CT_FN)
            return "extern fn(..)";
        if (to->kind == CT_NAME && !strcmp(to->name, "char"))
            return "str or rawptr";
        return "rawptr or ptr[T]";
    }
    if (r->kind == CT_ARRAY)
        return "a fixed array, [T; N]";
    if (is_record(r))
        return r->name[0] == 'u' ? xasprintf("an array of its size, [u8; %llu]",
                                             size_of(k, c))
                                 : "an extern struct";
    if (r->kind == CT_NAME && !strcmp(r->name, "_Bool"))
        return "bool";
    if (r->kind == CT_NAME && is_float_name(r->name))
        return !strcmp(r->name, "float") ? "f32" : "float";
    if (is_c_int(r)) {
        int sgn = (int)cfact(&k->f, xasprintf("SL_SIGNED(%s)",
                                              ctype_text(k->h, c, "")));
        unsigned long long n = size_of(k, c);
        return n == 8 ? (sgn ? "int or i64" : "int or u64") : int_name(n, sgn);
    }
    return NULL;
}

/* `t` as it is written: [u8; 4], which is fixed[u8;4] inside. */
static const char *show(const char *t) {
    long long n;
    if (!is_fixed(t))
        return t;
    char *e = fixed_parts(t, &n);
    return xasprintf("[%s; %lld]", show(e), n);
}

static char *mismatch(K *k, const char *t, CType *c) {
    const char *want = slang_name(k, c);
    return xasprintf("is %s, but in C it is '%s'%s%s", show(t),
                     ctype_text(k->h, c, ""),
                     want ? ": write " : ", which slang has no type for",
                     want ? want : "");
}

/* The size slang gives a type an extern struct can hold, and *align. */
static long long slang_size(CG *cg, const char *t, long long *align) {
    int sgn;
    if (is_fixed(t)) {
        long long n;
        char *e = fixed_parts(t, &n);
        return n * slang_size(cg, e, align);
    }
    StructDef *sd = struct_find_canon(cg, t);
    if (sd) {
        long long at = 0, most = 1, a;
        for (int i = 0; i < sd->nfields; i++) {
            long long n = slang_size(cg, sd->ftypes[i], &a);
            at = (at + a - 1) / a * a + n;
            if (a > most)
                most = a;
        }
        *align = most;
        return (at + most - 1) / most * most;
    }
    *align = !strcmp(t, "bool") ? 1 : is_num(t) ? num_size(t, &sgn) : 8;
    return *align;
}

/* What is wrong with slang's `t` for C's `c`, or NULL. */
static char *check_type(K *k, const char *t, CType *c) {
    CType *r = resolve(k, c);
    char *inner;
    long long align;
    (void)slang_name(k, c); /* its questions, for either pass */

    if (is_fixed(t)) {
        long long n;
        char *e = fixed_parts(t, &n);
        unsigned long long size = r->kind == CT_FN ? 0 : size_of(k, c);
        if (r->kind == CT_ARRAY) {
            char *bad = check_type(k, e, r->of);
            if (bad)
                return xasprintf("holds an element that %s", bad);
        } else if (!is_record(r) || !is_num(e)) {
            return mismatch(k, t, c);
        }
        if (k->f.asked && size != (unsigned long long)slang_size(k->cg, t, &align))
            return xasprintf("is %s, %lld bytes, but in C '%s' is %llu bytes",
                             show(t), slang_size(k->cg, t, &align),
                             ctype_text(k->h, c, ""), size);
        return NULL;
    }
    if (r->kind == CT_ARRAY)
        return mismatch(k, t, c);

    if (is_num(t)) {
        int sgn, size = num_size(t, &sgn);
        if (is_flt(t)) {
            if (r->kind != CT_NAME || !is_float_name(r->name) ||
                size != (!strcmp(r->name, "float") ? 4 : 8))
                return mismatch(k, t, c);
            return NULL;
        }
        if (!is_c_int(r))
            return mismatch(k, t, c);
        unsigned long long csize = size_of(k, c);
        int csgn = (int)cfact(&k->f, xasprintf("SL_SIGNED(%s)",
                                               ctype_text(k->h, c, "")));
        if (!k->f.asked)
            return NULL;
        /* int is a count or a size as often as a signed number, and char is
           whichever the machine has */
        int either = !strcmp(t, "int") || !strcmp(r->name, "char");
        if ((int)csize != size || (csgn != sgn && !either))
            return mismatch(k, t, c);
        return NULL;
    }
    if (!strcmp(t, "bool"))
        return r->kind == CT_NAME && !strcmp(r->name, "_Bool")
                   ? NULL
                   : mismatch(k, t, c);

    StructDef *sd = struct_find_canon(k->cg, t);
    if (sd) {
        CType want;
        memset(&want, 0, sizeof(want));
        want.kind = CT_NAME;
        want.name = sd->cname;
        CType *w = resolve(k, &want);
        if (!is_record(r) || w->kind != CT_NAME || strcmp(w->name, r->name))
            return is_record(r)
                       ? xasprintf("is %s (C's '%s'), but in C it is '%s'",
                                   sd->name, sd->cname,
                                   ctype_text(k->h, c, ""))
                       : mismatch(k, sd->name, c);
        return NULL;
    }

    /* the rest are pointers */
    if (r->kind != CT_PTR)
        return mismatch(k, t, c);
    CType *to = resolve(k, r->of);
    if (is_cfn(t)) {
        if (is_c_void(to))
            return NULL; /* dlsym's kind of parameter */
        if (to->kind != CT_FN)
            return mismatch(k, t, c);
        char **ps, *ret;
        int n = fn_parts(t + 7, &ps, &ret); /* past "extern " */
        if (n != to->nparams || to->variadic)
            return xasprintf("takes %d parameter%s, but in C it is '%s'", n,
                             n == 1 ? "" : "s", ctype_text(k->h, c, ""));
        for (int i = 0; i < n; i++) {
            char *bad = check_type(k, ps[i], ctype_param(k->h, to->params[i]));
            if (bad)
                return xasprintf("has a parameter %d that %s", i + 1, bad);
        }
        CType *cr = resolve(k, to->of);
        if (!ret)
            return is_c_void(cr) ? NULL
                                 : xasprintf("returns nothing, but C expects "
                                             "'%s'", ctype_text(k->h, to->of, ""));
        char *bad = is_c_void(cr) ? xasprintf("is %s, but C expects nothing",
                                              ret)
                                  : check_type(k, ret, to->of);
        return bad ? xasprintf("has a result that %s", bad) : NULL;
    }
    int one_byte = to->kind == CT_NAME &&
                   (!strcmp(to->name, "char") || !strcmp(to->name, "void") ||
                    !strcmp(to->name, "unsigned char") ||
                    !strcmp(to->name, "signed char"));
    if (is_bytes(t))
        return xasprintf("is bytes, which C gets as slang's own object, but "
                         "in C it is '%s': write rawptr, and pass "
                         "bytes_ptr(b)", ctype_text(k->h, c, ""));
    if (is_str(t) || !strcmp(t, "opt[str]"))
        return one_byte ? NULL : mismatch(k, t, c);
    if (type_wrap(t, &inner) == TW_PTR && !is_c_void(to)) {
        char *bad = check_type(k, inner, r->of);
        return bad ? xasprintf("points to a value that %s", bad) : NULL;
    }
    return NULL; /* rawptr */
}

static void report(K *k, int line, const char *fmt, ...) {
    if (!k->f.asked)
        return;
    va_list ap;
    va_start(ap, fmt);
    diag_vreport(k->file, line, fmt, ap, "");
    va_end(ap);
}

static void check_fn(K *k, FuncDecl *f, FuncSig *sig) {
    CDecl *d = cdecls_find(&k->h->fns, f->name);
    if (!d) {
        report(k, f->line,
               "extern fn '%s' is not declared in %s; include the header that "
               "has it, or declare it in a .sl file without an include, where "
               "nothing is checked", f->name, k->names);
        return;
    }
    CType *c = d->type;
    if (sig->nparams != c->nparams) {
        if (c->variadic && sig->nparams > c->nparams)
            report(k, f->line,
                   "extern fn '%s' takes '...' in C, which slang cannot pass; "
                   "call it from a C file: link \"./shim.c\"", f->name);
        else
            report(k, f->line,
                   "extern fn '%s' has %d parameter%s, but C's has %d: %s",
                   f->name, sig->nparams, sig->nparams == 1 ? "" : "s",
                   c->nparams, ctype_text(k->h, c, f->name));
        return;
    }
    for (int i = 0; i < c->nparams; i++) {
        char *bad = check_type(k, sig->param_slang[i],
                               ctype_param(k->h, c->params[i]));
        if (bad)
            report(k, f->line, "extern fn '%s': parameter '%s' %s", f->name,
                   f->params[i], bad);
    }
    int is_void = is_c_void(resolve(k, c->of));
    if (!sig->ret_slang) {
        if (is_record(resolve(k, c->of)))
            report(k, f->line, "extern fn '%s' returns '%s' in C, a struct: "
                               "it cannot be left out", f->name,
                   ctype_text(k->h, c->of, ""));
        return; /* a number or pointer that is not wanted */
    }
    char *bad = is_void ? xasprintf("is %s, but in C it returns nothing",
                                    sig->ret_slang)
                        : check_type(k, sig->ret_slang, c->of);
    if (bad)
        report(k, f->line, "extern fn '%s': the result %s", f->name, bad);
}

/* The names of its fields, for a message. */
static char *field_names(CStruct *s) {
    StrBuf b;
    sb_init(&b);
    for (int i = 0; i < s->nfields && i < 24; i++) {
        sb_append(&b, i ? ", " : "");
        sb_append(&b, s->fields[i].name ? s->fields[i].name : "(unnamed)");
    }
    return b.data ? b.data : xstrdup("");
}

static void check_struct(K *k, StructDef *sd) {
    CType name;
    memset(&name, 0, sizeof(name));
    name.kind = CT_NAME;
    name.name = sd->cname;
    CType *r = resolve(k, &name);
    CStruct *s = r->kind == CT_NAME ? cheader_struct(k->h, r->name) : NULL;
    if (!s) {
        const char *tagged = xasprintf("struct %s", sd->cname);
        if (cheader_struct(k->h, tagged))
            report(k, sd->line,
                   "extern struct '%s' is '%s' in C: write extern struct %s "
                   "`c:\"%s\"` {", sd->name, tagged, sd->name, tagged);
        else
            report(k, sd->line,
                   "extern struct '%s': no struct '%s' with fields in %s; "
                   "give its name in C with a tag, `c:\"struct x\"`",
                   sd->name, sd->cname, k->names);
        return;
    }
    long long at = 0, a;
    for (int i = 0; i < sd->nfields; i++) {
        const char *fc = struct_tag_c(sd->ftags ? sd->ftags[i] : NULL);
        if (!fc)
            fc = sd->fields[i];
        CField *f = NULL;
        for (int j = 0; j < s->nfields; j++)
            if (s->fields[j].name && !strcmp(s->fields[j].name, fc))
                f = &s->fields[j];
        long long size = slang_size(k->cg, sd->ftypes[i], &a);
        at = (at + a - 1) / a * a;
        if (f && f->bits) {
            report(k, sd->line,
                   "extern struct '%s': '%s' is a bitfield in C, which slang "
                   "cannot reach; use a C file: link \"./shim.c\"",
                   sd->name, fc);
            return;
        }
        if (f && f->type->kind == CT_NAME && strchr(f->type->name, '@'))
            f->type->spell =
                xasprintf("__typeof__(((%s *)0)->%s)", sd->cname, fc);
        char *bad = f ? check_type(k, sd->ftypes[i], f->type) : NULL;
        /* not listed: a macro, or inside an unnamed struct. C knows. */
        char *oq = xasprintf("offsetof(%s, %s)", sd->cname, fc);
        unsigned long long off = cfact(&k->f, oq);
        unsigned long long csize =
            f ? (unsigned long long)size
              : cfact(&k->f, xasprintf("sizeof(((%s *)0)->%s)", sd->cname, fc));
        for (int q = 0; q < k->f.n; q++)
            if (k->f.failed[q] && !strcmp(k->f.exprs[q], oq)) {
                report(k, sd->line,
                       "extern struct '%s': C's '%s' has no field '%s'; it "
                       "has %s. A field with another name takes a tag, "
                       "`c:\"name\"`", sd->name, sd->cname, fc,
                       field_names(s));
                return;
            }
        if (bad) {
            report(k, sd->line, "extern struct '%s': field '%s' %s", sd->name,
                   sd->fields[i], bad);
            return; /* the rest would be off because of it */
        }
        if (k->f.asked && csize != (unsigned long long)size) {
            report(k, sd->line,
                   "extern struct '%s': field '%s' is %s, %lld bytes, but in "
                   "C it is %llu", sd->name, sd->fields[i], show(sd->ftypes[i]),
                   size, csize);
            return;
        }
        if (k->f.asked && off != (unsigned long long)at) {
            report(k, sd->line,
                   "extern struct '%s': field '%s' is at byte %lld, but in C "
                   "at %llu; every field must be here, in C's order: %s",
                   sd->name, sd->fields[i], at, off, field_names(s));
            return;
        }
        at += size;
    }
    long long whole = slang_size(k->cg, sd->canonical, &a);
    unsigned long long csize =
        cfact(&k->f, xasprintf("sizeof(%s)", sd->cname));
    if (k->f.asked && csize != (unsigned long long)whole)
        report(k, sd->line,
               "extern struct '%s' is %lld bytes, but C's '%s' is %llu; every "
               "field must be here, in C's order: %s", sd->name, whole,
               sd->cname, csize, field_names(s));
}

static void check(K *k, Program *prog) {
    for (int i = 0; i < prog->nfuncs; i++) {
        FuncDecl *f = prog->funcs[i];
        if (f->is_extern && !f->is_export && f->file &&
            !strcmp(f->file, k->file))
            check_fn(k, f, sig_of_decl(k->cg, f));
    }
    for (int i = 0; i < k->cg->structs.count; i++) {
        StructDef *sd = k->cg->structs.items[i];
        if (sd->is_extern && sd->file && !strcmp(sd->file, k->file))
            check_struct(k, sd);
    }
}

/* The headers `file` includes, as C lines. */
static char *include_lines(Program *prog, const char *file, char **names) {
    StrBuf b, n;
    sb_init(&b);
    sb_init(&n);
    for (int i = 0; i < prog->nincludes; i++) {
        Include *in = &prog->includes[i];
        if (strcmp(in->file, file))
            continue;
        if (!strncmp(in->name, "./", 2)) {
            const char *slash = strrchr(file, '/');
            sb_append(&b, xasprintf("#include \"%.*s%s\"\n",
                                    slash ? (int)(slash - file + 1) : 0, file,
                                    in->name + 2));
        } else {
            sb_append(&b, xasprintf("#include <%s>\n", in->name));
        }
        sb_append(&n, n.len ? " or " : "");
        sb_append(&n, in->name);
    }
    *names = n.data;
    return b.data;
}

/* The compiler's first complaint, without the file it is about. */
static char *first_error(const char *said) {
    const char *e = strstr(said, "error: ");
    e = e ? e + 7 : said;
    return xasprintf("%.*s", (int)strcspn(e, "\n"), e);
}

void check_includes(CG *cg, Package *pkgs, int npkgs) {
    int before = diag_count();
    for (int i = 0; i < npkgs; i++) {
        Program *prog = pkgs[i].prog;
        for (int j = 0; prog && j < prog->nincludes; j++) {
            Include *in = &prog->includes[j];
            int seen = 0;
            for (int q = 0; q < j; q++)
                seen |= !strcmp(prog->includes[q].file, in->file);
            if (seen)
                continue;
            K k;
            memset(&k, 0, sizeof(k));
            k.cg = cg;
            k.file = in->file;
            char *names, *said;
            char *lines = include_lines(prog, in->file, &names);
            k.names = names;
            k.h = cheader_read(lines, &said);
            if (!k.h) {
                diag_report(in->file, in->line,
                            "include: the C compiler says: %s. A header "
                            "outside its usual places is found through "
                            "CPATH", first_error(said));
                continue;
            }
            const char *saved = cg->cur_pkg;
            cg->cur_pkg = pkgs[i].name;
            check(&k, prog);
            int known = cfacts_ask(&k.f, lines, &said);
            k.f.asked = 1;
            if (known)
                check(&k, prog);
            else
                diag_report(in->file, in->line,
                            "include: the C compiler says: %s",
                            first_error(said));
            cg->cur_pkg = saved;
        }
    }
    if (diag_count() > before)
        exit(1);
}
