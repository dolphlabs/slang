/* Reads C headers. See cheader.h. */
#include "cheader.h"
#include "common.h"

#include <ctype.h>
#include <unistd.h>

const char *cheader_cc = "cc";
/* A rejected question is an error, to be told apart by its line. gcc would
 * give the line of the macro it uses; clang would stop at 20. */
static const char *per_line = "-ftrack-macro-expansion=0";

/* ---- tokens ---- */

typedef enum { C_END, C_ID, C_NUM, C_STR, C_PUNCT } CTok;

typedef struct {
    CTok kind;
    char *s;
    const char *file;
} CToken;

typedef struct {
    CToken *t;
    int n, cap, pos;
    CHeader *h;
    const char *main_file;
    int nanon;
} P;

static void decl_push(CDecls *d, const char *name, CType *type, char *text,
                      const char *file) {
    if (d->n == d->cap) {
        d->cap = d->cap ? d->cap * 2 : 64;
        d->items = (CDecl *)xrealloc(d->items, (size_t)d->cap * sizeof(CDecl));
    }
    d->items[d->n++] = (CDecl){xstrdup(name), type, text, file, 0};
}

CDecl *cdecls_find(CDecls *d, const char *name) {
    for (int i = d->n - 1; i >= 0; i--)
        if (!strcmp(d->items[i].name, name))
            return &d->items[i];
    return NULL;
}

CStruct *cheader_struct(CHeader *h, const char *name) {
    for (int i = h->nstructs - 1; i >= 0; i--)
        if (!strcmp(h->structs[i].name, name))
            return &h->structs[i];
    return NULL;
}

static char *cut(const char *s, size_t n) {
    char *r = (char *)xmalloc(n + 1);
    memcpy(r, s, n);
    r[n] = '\0';
    return r;
}

static void tok_push(P *p, CTok kind, const char *s, size_t n,
                     const char *file) {
    if (p->n == p->cap) {
        p->cap = p->cap ? p->cap * 2 : 4096;
        p->t = (CToken *)xrealloc(p->t, (size_t)p->cap * sizeof(CToken));
    }
    p->t[p->n++] = (CToken){kind, cut(s, n), file};
}

/* A line that starts with '#': `# 12 "file.h" 1`, a #define kept by -dD, or
 * a #pragma. */
static const char *lex_directive(P *p, const char *s, const char *file) {
    const char *end = strchr(s, '\n');
    if (!end)
        end = s + strlen(s);
    const char *q = s + 1;
    while (*q == ' ')
        q++;
    if (isdigit((unsigned char)*q)) {
        const char *a = memchr(q, '"', (size_t)(end - q));
        const char *b = a ? memchr(a + 1, '"', (size_t)(end - a - 1)) : NULL;
        if (!b)
            return file;
        char *to = cut(a + 1, (size_t)(b - a - 1));
        if (!p->main_file)
            p->main_file = to;
        /* the first one entered from the file that includes it; a compiler
           may read one of its own before that */
        else if (!p->h->first_file && *to != '<' &&
                 !strcmp(file, p->main_file) && strcmp(to, p->main_file))
            p->h->first_file = to;
        else if (p->h->first_file && *to != '<' &&
                 !strcmp(file, p->h->first_file) && b[1] == ' ' && b[2] == '1') {
            CHeader *h = p->h;
            h->uses = (const char **)xrealloc(
                h->uses, (size_t)(h->nuses + 1) * sizeof(char *));
            h->uses[h->nuses++] = to;
        }
        return strcmp(file, to) ? to : file;
    } else if (!strncmp(q, "define ", 7)) {
        q += 7;
        const char *n = q;
        while (q < end && (isalnum((unsigned char)*q) || *q == '_'))
            q++;
        if (q < end && *q == ' ') /* one that takes no arguments */
            decl_push(&p->h->macros, cut(n, (size_t)(q - n)), NULL,
                      cut(q + 1, (size_t)(end - q - 1)), file);
    }
    return file;
}

static void lex(P *p, const char *s) {
    const char *file = "";
    int bol = 1;
    while (*s) {
        if (*s == '\n') {
            bol = 1;
            s++;
            continue;
        }
        if (isspace((unsigned char)*s)) {
            s++;
            continue;
        }
        if (bol && *s == '#') {
            file = lex_directive(p, s, file);
            while (*s && *s != '\n')
                s++;
            continue;
        }
        bol = 0;
        const char *b = s;
        CTok kind = C_PUNCT;
        if (isalpha((unsigned char)*s) || *s == '_' || *s == '$') {
            while (isalnum((unsigned char)*s) || *s == '_' || *s == '$')
                s++;
            kind = C_ID;
        } else if (isdigit((unsigned char)*s)) {
            while (isalnum((unsigned char)*s) || *s == '.' ||
                   ((*s == '+' || *s == '-') && strchr("eEpP", s[-1])))
                s++;
            kind = C_NUM;
        } else if (*s == '"' || *s == '\'') {
            char q = *s++;
            while (*s && *s != q && *s != '\n')
                s += *s == '\\' && s[1] ? 2 : 1;
            if (*s == q)
                s++;
            kind = q == '"' ? C_STR : C_NUM;
        } else if (!strncmp(s, "...", 3)) {
            s += 3;
        } else if (s[1] && ((s[1] == '=' && strchr("=!<>", *s)) ||
                            (s[1] == *s && strchr("<>&|", *s)))) {
            s += 2;
        } else {
            s++;
        }
        tok_push(p, kind, b, (size_t)(s - b), file);
    }
    tok_push(p, C_END, "", 0, file);
}

static CToken *cur(P *p) { return &p->t[p->pos]; }
static int at(P *p, const char *s) {
    return cur(p)->kind != C_STR && !strcmp(cur(p)->s, s);
}
static int next_is(P *p, const char *s) {
    return cur(p)->kind != C_END && !strcmp(p->t[p->pos + 1].s, s);
}
static void step(P *p) {
    if (cur(p)->kind != C_END)
        p->pos++;
}
static int take(P *p, const char *s) {
    if (!at(p, s))
        return 0;
    step(p);
    return 1;
}

static int one_of(const char *s, const char *const *list) {
    for (; *list; list++)
        if (!strcmp(s, *list))
            return 1;
    return 0;
}

/* At an opening bracket: past the one that closes it. */
static void skip_group(P *p) {
    int depth = 0;
    do {
        if (at(p, "(") || at(p, "[") || at(p, "{"))
            depth++;
        else if (at(p, ")") || at(p, "]") || at(p, "}"))
            depth--;
        step(p);
    } while (depth > 0 && cur(p)->kind != C_END);
}

/* The tokens from `from` up to here, as text. */
static char *text_from(P *p, int from) {
    StrBuf b;
    sb_init(&b);
    for (int i = from; i < p->pos; i++) {
        if (i > from)
            sb_append(&b, " ");
        sb_append(&b, p->t[i].s);
    }
    return b.data ? b.data : xstrdup("");
}

/* ---- types ---- */

static CType *ct_new(CTypeKind kind, CType *of) {
    CType *t = (CType *)xmalloc(sizeof(CType));
    memset(t, 0, sizeof(*t));
    t->kind = kind;
    t->of = of;
    return t;
}

static CType *ct_name(char *name) {
    CType *t = ct_new(CT_NAME, NULL);
    t->name = name;
    return t;
}

/* Words that say nothing about the type here. */
static int skip_noise(P *p) {
    static const char *const words[] = {
        "volatile", "__volatile__", "__volatile", "restrict", "__restrict",
        "__restrict__", "_Nullable", "_Nonnull", "_Null_unspecified",
        "__extension__", "inline", "__inline", "__inline__", "_Noreturn",
        "register", "auto", "_Thread_local", "__thread", "__unaligned", NULL};
    static const char *const calls[] = {"__attribute__", "__attribute",
                                        "__asm__", "__asm", "asm", "_Alignas",
                                        "__declspec", NULL};
    if (cur(p)->kind != C_ID)
        return 0;
    if (one_of(cur(p)->s, words)) {
        step(p);
        return 1;
    }
    if (one_of(cur(p)->s, calls)) {
        step(p);
        if (at(p, "("))
            skip_group(p);
        return 1;
    }
    return 0;
}

/* what parse_specs found beside the type */
enum { SP_TYPEDEF = 1, SP_STATIC = 2 };
static CType *parse_specs(P *p, int *flags);
static CType *parse_declarator(P *p, CType *base, char **name);

static void parse_fields(P *p, CStruct *s) {
    while (!at(p, "}") && cur(p)->kind != C_END) {
        int from = p->pos;
        CType *base = parse_specs(p, NULL);
        while (base && !at(p, "}")) {
            CField f = {NULL, NULL, 0};
            f.type = parse_declarator(p, base, &f.name);
            if (take(p, ":")) {
                f.bits = 1;
                while (!at(p, ",") && !at(p, ";") && cur(p)->kind != C_END)
                    step(p);
            }
            while (skip_noise(p))
                ;
            s->fields = (CField *)xrealloc(
                s->fields, (size_t)(s->nfields + 1) * sizeof(CField));
            s->fields[s->nfields++] = f;
            if (!take(p, ","))
                break;
        }
        while (!at(p, ";") && !at(p, "}") && cur(p)->kind != C_END) {
            if (at(p, "(") || at(p, "[") || at(p, "{"))
                skip_group(p);
            else
                step(p);
        }
        take(p, ";");
        if (p->pos == from)
            step(p);
    }
}

static void parse_enumerators(P *p, const char *en) {
    while (!at(p, "}") && cur(p)->kind != C_END) {
        if (cur(p)->kind == C_ID)
            decl_push(&p->h->enumerators, cur(p)->s, NULL, xstrdup(en),
                      cur(p)->file);
        while (!at(p, ",") && !at(p, "}") && cur(p)->kind != C_END) {
            if (at(p, "("))
                skip_group(p);
            else
                step(p);
        }
        take(p, ",");
    }
}

/* At struct, union or enum. */
static CType *parse_tagged(P *p) {
    char *kw = cur(p)->s;
    const char *file = cur(p)->file;
    step(p);
    while (skip_noise(p))
        ;
    char *name;
    if (cur(p)->kind == C_ID) {
        name = xasprintf("%s %s", kw, cur(p)->s);
        step(p);
    } else {
        name = xasprintf("%s @%d", kw, ++p->nanon);
    }
    while (skip_noise(p))
        ;
    if (!strcmp(kw, "enum") && take(p, ":")) /* its integer type */
        parse_specs(p, NULL);
    if (!at(p, "{"))
        return ct_name(name);
    step(p);
    if (!strcmp(kw, "enum")) {
        decl_push(&p->h->enums, name, NULL, NULL, file);
        parse_enumerators(p, name);
    } else {
        CStruct s = {name, NULL, NULL, 0, file};
        parse_fields(p, &s);
        CHeader *h = p->h;
        h->structs = (CStruct *)xrealloc(
            h->structs, (size_t)(h->nstructs + 1) * sizeof(CStruct));
        h->structs[h->nstructs++] = s;
    }
    take(p, "}");
    return ct_name(name);
}

/* The one spelling for `unsigned long int`, `long unsigned` and so on. */
static char *builtin_name(int uns, int sgn, int shorts, int longs, int chars,
                          int fp, const char *other) {
    if (other)
        return xstrdup(other);
    if (fp == 1)
        return xstrdup("float");
    if (fp == 2)
        return xstrdup(longs ? "long double" : "double");
    if (chars)
        return xstrdup(uns ? "unsigned char" : sgn ? "signed char" : "char");
    return xasprintf("%s%s", uns ? "unsigned " : "",
                     shorts ? "short" : longs > 1 ? "long long"
                                      : longs    ? "long"
                                                 : "int");
}

/* Everything before the declarator. NULL when no type is there. */
static CType *parse_specs(P *p, int *flags) {
    static const char *const exact[] = {
        "void", "_Bool", "bool", "__int128", "__int128_t", "__uint128_t",
        "_Float16", "__fp16", "_Float32", "_Float64", "_Float128",
        "__float128", "_Float32x", "_Float64x", "__builtin_va_list", NULL};
    int is_const = 0, uns = 0, sgn = 0, shorts = 0, longs = 0, chars = 0,
        ints = 0, fp = 0, any = 0;
    const char *other = NULL;
    CType *t = NULL;
    for (;;) {
        CToken *k = cur(p);
        if (skip_noise(p))
            continue;
        if (k->kind != C_ID)
            break;
        const char *s = k->s;
        if (!strcmp(s, "typedef")) {
            if (flags)
                *flags |= SP_TYPEDEF;
        } else if (!strcmp(s, "static")) {
            if (flags)
                *flags |= SP_STATIC;
        } else if (!strcmp(s, "extern")) {
            ;
        } else if (!strcmp(s, "const") || !strcmp(s, "__const") ||
                   !strcmp(s, "__const__")) {
            is_const = 1;
        } else if (!strcmp(s, "unsigned")) {
            uns = any = 1;
        } else if (!strcmp(s, "signed") || !strcmp(s, "__signed__") ||
                   !strcmp(s, "__signed")) {
            sgn = any = 1;
        } else if (!strcmp(s, "short")) {
            shorts = any = 1;
        } else if (!strcmp(s, "long")) {
            longs++;
            any = 1;
        } else if (!strcmp(s, "char")) {
            chars = any = 1;
        } else if (!strcmp(s, "int")) {
            ints = any = 1;
        } else if (!strcmp(s, "float")) {
            fp = any = 1;
        } else if (!strcmp(s, "double")) {
            fp = 2;
            any = 1;
        } else if (!strcmp(s, "_Complex") || !strcmp(s, "__complex__")) {
            other = "_Complex double"; /* no slang type has its shape */
            any = 1;
        } else if (t || other) {
            break;
        } else if (one_of(s, exact)) {
            other = !strcmp(s, "bool") ? "_Bool" : s;
            any = 1;
        } else if (!strcmp(s, "struct") || !strcmp(s, "union") ||
                   !strcmp(s, "enum")) {
            if (any)
                break;
            t = parse_tagged(p);
            continue;
        } else if (!strcmp(s, "__typeof__") || !strcmp(s, "typeof") ||
                   !strcmp(s, "__typeof") || !strcmp(s, "_Atomic")) {
            int from = p->pos;
            step(p);
            if (!at(p, "("))
                continue; /* _Atomic as a qualifier */
            skip_group(p);
            t = ct_name(text_from(p, from));
            continue;
        } else if (any) {
            break; /* the name being declared */
        } else {
            t = ct_name(xstrdup(s));
        }
        step(p);
    }
    (void)ints;
    if (!t) {
        if (!any)
            return NULL;
        t = ct_name(
            builtin_name(uns, sgn, shorts, longs, chars, fp, other));
    }
    t->is_const = is_const;
    return t;
}

static CType *parse_params(P *p, CType *ret) {
    CType *f = ct_new(CT_FN, ret);
    step(p); /* ( */
    if (at(p, "void") && next_is(p, ")"))
        step(p);
    while (!at(p, ")") && cur(p)->kind != C_END) {
        if (take(p, "...")) {
            f->variadic = 1;
            break;
        }
        char *name = NULL;
        CType *base = parse_specs(p, NULL);
        if (!base)
            break; /* an old-style list of names */
        CType *t = parse_declarator(p, base, &name);
        if (t->kind == CT_ARRAY)
            t = ct_new(CT_PTR, t->of);
        else if (t->kind == CT_FN)
            t = ct_new(CT_PTR, t);
        size_t n = (size_t)f->nparams + 1;
        f->params = (CType **)xrealloc(f->params, n * sizeof(CType *));
        f->pnames = (char **)xrealloc(f->pnames, n * sizeof(char *));
        f->params[f->nparams] = t;
        f->pnames[f->nparams++] = name;
        while (skip_noise(p))
            ;
        if (!take(p, ","))
            break;
    }
    while (!at(p, ")") && cur(p)->kind != C_END) {
        if (at(p, "(") || at(p, "[") || at(p, "{"))
            skip_group(p);
        else
            step(p);
    }
    take(p, ")");
    return f;
}

static CType *parse_suffix(P *p, CType *base) {
    while (skip_noise(p))
        ;
    if (at(p, "[")) {
        int from = p->pos + 1;
        skip_group(p);
        p->pos--;
        char *len = text_from(p, from);
        p->pos++;
        CType *a = ct_new(CT_ARRAY, parse_suffix(p, base));
        a->len = len;
        return a;
    }
    if (at(p, "(")) {
        CType *f = parse_params(p, NULL);
        f->of = parse_suffix(p, base);
        return f;
    }
    return base;
}

static int starts_type(P *p) {
    static const char *const kw[] = {
        "const", "void", "char", "short", "int", "long", "float", "double",
        "signed", "unsigned", "_Bool", "bool", "struct", "union", "enum",
        "volatile", "register", "__const", NULL};
    CToken *k = cur(p);
    return k->kind == C_ID &&
           (one_of(k->s, kw) || cdecls_find(&p->h->typedefs, k->s));
}

static CType *parse_declarator(P *p, CType *base, char **name) {
    for (;;) {
        if (skip_noise(p) || take(p, "const") || take(p, "__const"))
            continue;
        if (!at(p, "*") && !at(p, "^"))
            break;
        step(p);
        base = ct_new(CT_PTR, base);
    }
    if (at(p, "(")) {
        /* `(*name)(..)`, or the parameters of a type with no name */
        p->pos++;
        int nested = !at(p, ")") && !at(p, "...") && !starts_type(p);
        p->pos--;
        if (nested) {
            step(p);
            CType hole;
            memset(&hole, 0, sizeof(hole));
            CType *slot = ct_new(CT_NAME, NULL);
            CType *in = parse_declarator(p, slot, name);
            take(p, ")");
            CType *outer = parse_suffix(p, base);
            if (in == slot)
                return outer;
            *slot = *outer;
            return in;
        }
    } else if (cur(p)->kind == C_ID) {
        *name = cur(p)->s;
        step(p);
    }
    return parse_suffix(p, base);
}

static void parse_external(P *p) {
    const char *file = cur(p)->file;
    if (at(p, "_Static_assert") || at(p, "static_assert")) {
        step(p);
        skip_group(p);
        return;
    }
    if (take(p, ";"))
        return;
    int flags = 0;
    CType *base = parse_specs(p, &flags);
    while (base && !at(p, ";") && cur(p)->kind != C_END) {
        char *name = NULL;
        CType *t = parse_declarator(p, base, &name);
        while (skip_noise(p))
            ;
        if (name && flags & SP_TYPEDEF) {
            decl_push(&p->h->typedefs, name, t, NULL, file);
            CStruct *s =
                t->kind == CT_NAME ? cheader_struct(p->h, t->name) : NULL;
            if (s && !s->alias)
                s->alias = name;
        } else if (name && t->kind == CT_FN) {
            decl_push(&p->h->fns, name, t, NULL, file);
            p->h->fns.items[p->h->fns.n - 1].is_static = flags & SP_STATIC;
        }
        if (at(p, "{")) { /* a body: nothing follows it */
            skip_group(p);
            return;
        }
        if (at(p, "="))
            while (!at(p, ",") && !at(p, ";") && cur(p)->kind != C_END) {
                if (at(p, "(") || at(p, "{") || at(p, "["))
                    skip_group(p);
                else
                    step(p);
            }
        if (!take(p, ","))
            break;
    }
    /* whatever was not understood ends here */
    while (!take(p, ";") && cur(p)->kind != C_END) {
        if (at(p, "{")) {
            skip_group(p);
            if (!at(p, ";"))
                return;
        } else if (at(p, "(") || at(p, "[")) {
            skip_group(p);
        } else {
            step(p);
        }
    }
}

CType *ctype_resolve(CHeader *h, CType *t) {
    for (int i = 0; i < 64 && t->kind == CT_NAME; i++) {
        CDecl *d = cdecls_find(&h->typedefs, t->name);
        if (!d)
            break;
        t = d->type;
    }
    return t;
}

CType *ctype_param(CHeader *h, CType *t) {
    CType *r = ctype_resolve(h, t);
    return r->kind == CT_ARRAY ? ct_new(CT_PTR, r->of) : t;
}

char *ctype_text(CHeader *h, CType *t, const char *inner) {
    switch (t->kind) {
    case CT_NAME: {
        const char *n = t->name;
        CStruct *s = strchr(n, '@') ? cheader_struct(h, n) : NULL;
        if (t->spell)
            n = t->spell;
        else if (s && s->alias)
            n = s->alias;
        return xasprintf("%s%s%s%s", t->is_const ? "const " : "", n,
                         *inner ? " " : "", inner);
    }
    case CT_PTR: {
        int wrap = t->of->kind == CT_FN || t->of->kind == CT_ARRAY;
        return ctype_text(h, t->of,
                          xasprintf(wrap ? "(*%s)" : "*%s", inner));
    }
    case CT_ARRAY:
        return ctype_text(h, t->of, xasprintf("%s[%s]", inner, t->len));
    case CT_FN: {
        StrBuf b;
        sb_init(&b);
        sb_append(&b, inner);
        sb_append(&b, "(");
        for (int i = 0; i < t->nparams; i++) {
            sb_append(&b, i ? ", " : "");
            sb_append(&b, ctype_text(h, t->params[i], ""));
        }
        sb_append(&b, t->variadic ? ", ...)" : t->nparams ? ")" : "void)");
        return ctype_text(h, t->of, b.data);
    }
    }
    return NULL;
}

/* ---- running the compiler ---- */

static char *read_all(const char *path, size_t *n) {
    FILE *f = fopen(path, "rb");
    if (!f)
        return NULL;
    StrBuf b;
    sb_init(&b);
    char buf[65536];
    size_t got;
    while ((got = fread(buf, 1, sizeof(buf), f)) > 0)
        sb_append_n(&b, buf, got);
    fclose(f);
    if (n)
        *n = b.len;
    return b.data ? b.data : xstrdup("");
}

/* Compiles `src` with `flags`; the output, or NULL with *said. */
static char *run_cc(const char *src, const char *flags, size_t *n,
                    char **said) {
    const char *tmp = getenv("TMPDIR");
    static int seq;
    char *base = xasprintf("%s/slang-h-%ld-%d", tmp && *tmp ? tmp : "/tmp",
                           (long)getpid(), seq++);
    char *in = xasprintf("%s.c", base), *out = xasprintf("%s.out", base),
         *err = xasprintf("%s.err", base);
    FILE *f = fopen(in, "w");
    if (!f) {
        *said = xasprintf("cannot write %s", in);
        return NULL;
    }
    fputs(src, f);
    fclose(f);
    char *cmd = xasprintf("LC_ALL=C %s -w -D_GNU_SOURCE %s '%s' -o '%s' 2>'%s'",
                          cheader_cc, flags, in, out, err);
    int st = system(cmd);
    *said = read_all(err, NULL);
    char *got = st == 0 ? read_all(out, n) : NULL;
    remove(in);
    remove(out);
    remove(err);
    return got;
}

CHeader *cheader_read(const char *includes, char **said) {
    char *text = run_cc(includes, "-E -dD", NULL, said);
    if (!text)
        return NULL;
    CHeader *h = (CHeader *)xmalloc(sizeof(CHeader));
    memset(h, 0, sizeof(*h));
    P p;
    memset(&p, 0, sizeof(p));
    p.h = h;
    lex(&p, text);
    if (cdecls_find(&h->macros, "__clang__"))
        per_line = "-ferror-limit=0";
    while (cur(&p)->kind != C_END) {
        int from = p.pos;
        parse_external(&p);
        if (p.pos == from)
            step(&p);
    }
    return h;
}

unsigned long long cfact(CFacts *f, const char *expr) {
    for (int i = 0; i < f->n; i++)
        if (!strcmp(f->exprs[i], expr))
            return f->vals[i];
    if (f->asked)
        return 0;
    if (f->n == f->cap) {
        f->cap = f->cap ? f->cap * 2 : 64;
        size_t c = (size_t)f->cap;
        f->exprs = (char **)xrealloc(f->exprs, c * sizeof(char *));
        f->failed = (int *)xrealloc(f->failed, c * sizeof(int));
        f->known = (int *)xrealloc(f->known, c * sizeof(int));
        f->vals = (unsigned long long *)xrealloc(
            f->vals, c * sizeof(unsigned long long));
    }
    f->exprs[f->n] = xstrdup(expr);
    f->failed[f->n] = f->known[f->n] = 0;
    f->vals[f->n++] = 0;
    return 0;
}

/* Each answer is an array of characters, found in the object file by the
 * mark it starts with: "@slang:" its number in 6 digits, ":" and its value
 * in 16 hex digits. Not one made for link-time optimisation, if the user's
 * compiler command asks for that: it holds no such data. */
#define FACT_MARK "@slang:"

/* 1 when every question left has its answer, 0 when some were rejected, -1
 * when the compiler failed over something else. */
static int ask_once(CFacts *f, const char *includes, char **said) {
    StrBuf b;
    sb_init(&b);
    sb_append(&b, includes);
    sb_append(&b,
              "\n#include <stddef.h>\n"
              "#define SL_D(v, i) (char)('0' + "
              "(((unsigned long long)(v) >> (i)) & 15) + "
              "((((unsigned long long)(v) >> (i)) & 15) > 9 ? 39 : 0))\n"
              "#define SL_SIGNED(T) _Generic(*(T *)0, signed char: 1, "
              "short: 1, int: 1, long: 1, long long: 1, default: 0)\n");
    for (int i = 0; i < f->n; i++) {
        if (f->failed[i] || f->known[i])
            continue;
        sb_append(&b, xasprintf("#line %d \"slang-fact\"\n"
                                "const char sl_fact_%d[] = {",
                                i + 1, i));
        for (const char *c = FACT_MARK; *c; c++)
            sb_append(&b, xasprintf("'%c',", *c));
        char id[16];
        snprintf(id, sizeof(id), "%06d", i);
        for (int k = 0; k < 6; k++)
            sb_append(&b, xasprintf("'%c',", id[k]));
        sb_append(&b, "':'");
        for (int k = 60; k >= 0; k -= 4)
            sb_append(&b, xasprintf(",SL_D(%s,%d)", f->exprs[i], k));
        sb_append(&b, "};\n");
    }
    f->asked = 1;
    size_t n = 0;
    char *obj = run_cc(b.data, xasprintf("-c -O0 -fno-lto %s", per_line), &n, said);
    if (!obj) {
        int found = 0;
        for (const char *s = *said; (s = strstr(s, "slang-fact:")); s++) {
            int i = atoi(s + 11) - 1;
            /* its own errors, not the notes that point at it */
            const char *nl = strchr(s, '\n');
            const char *e = strstr(s, " error:");
            if (i >= 0 && i < f->n && e && (!nl || e < nl) && !f->failed[i])
                f->failed[i] = found = 1;
        }
        return found ? 0 : -1;
    }
    size_t m = strlen(FACT_MARK);
    for (size_t i = 0; i + m + 23 <= n; i++) {
        if (memcmp(obj + i, FACT_MARK, m))
            continue;
        int id = atoi(cut(obj + i + m, 6));
        if (id < f->n) {
            f->vals[id] = strtoull(cut(obj + i + m + 7, 16), NULL, 16);
            f->known[id] = 1;
        }
    }
    return 1;
}

int cfacts_ask(CFacts *f, const char *includes, char **said) {
    int st;
    while ((st = ask_once(f, includes, said)) == 0)
        ;
    return st == 1;
}
