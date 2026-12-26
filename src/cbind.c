/* slangc bind <header.h>: writes the slang declarations for a C header.
 *
 * What it writes starts with `include`, so every build checks it against the
 * header again. Anything with no slang spelling is left out with a comment
 * that says why. */
#include "cheader.h"
#include "codegen/internal.h"
#include "common.h"
#include "lexer.h"

#include <ctype.h>
#include <errno.h>
#include <string.h>
#include <unistd.h>

typedef struct {
    CHeader *h;
    CFacts f;
    const char *dir; /* headers under here count as part of this one */
    const char *path;
    int empty; /* the header declares no functions itself */
    char **structs; /* 1:1 with h->structs: its slang name, or NULL */
    const char **why; /* and why it has none */
    int *state; /* 0 not looked at, 1 being looked at, 2 done */
} B;

/* ---- names ---- */

/* May slang use this name for something it declares? */
static int name_ok(const char *n) {
    Lexer lx;
    lexer_init(&lx, n);
    return lexer_next(&lx).type == T_IDENT && !is_builtin_name(n) &&
           strncmp(n, "sl_", 3) && strcmp(n, "_");
}

static char *local_name(const char *n, int i) {
    if (!n)
        return xasprintf("a%d", i);
    return name_ok(n) ? xstrdup(n) : xasprintf("%s_", n);
}

/* ---- types ---- */

static CType *resolve(B *b, CType *t) { return ctype_resolve(b->h, t); }

static unsigned long long size_of(B *b, CType *t) {
    return cfact(&b->f, xasprintf("sizeof(%s)", ctype_text(b->h, t, "")));
}

static int is_named(CType *t, const char *n) {
    return t->kind == CT_NAME && !strcmp(t->name, n);
}

static int is_record(CType *t) {
    return t->kind == CT_NAME && (!strncmp(t->name, "struct ", 7) ||
                                  !strncmp(t->name, "union ", 6));
}

static int is_char(CType *t) { return is_named(t, "char"); }

/* Is it a typedef that ends at `size_t` or `ssize_t`: a count, which slang
 * keeps in an int. */
static int is_count(B *b, CType *t) {
    for (int i = 0; i < 64 && t->kind == CT_NAME; i++) {
        if (!strcmp(t->name, "size_t") || !strcmp(t->name, "ssize_t") ||
            !strcmp(t->name, "ptrdiff_t"))
            return 1;
        CDecl *d = cdecls_find(&b->h->typedefs, t->name);
        if (!d)
            return 0;
        t = d->type;
    }
    return 0;
}

/* A number, or NULL. */
static const char *number(B *b, CType *t) {
    static const char *const ints[] = {
        "char", "signed char", "unsigned char", "short", "unsigned short",
        "int", "unsigned int", "long", "unsigned long", "long long",
        "unsigned long long", NULL};
    CType *r = resolve(b, t);
    if (r->kind != CT_NAME)
        return NULL;
    if (!strcmp(r->name, "_Bool"))
        return "bool";
    if (!strcmp(r->name, "float"))
        return "f32";
    if (!strcmp(r->name, "double"))
        return "float";
    int is_int = !strncmp(r->name, "enum ", 5);
    for (int i = 0; ints[i]; i++)
        is_int |= !strcmp(r->name, ints[i]);
    if (!is_int)
        return NULL;
    char *text = ctype_text(b->h, t, "");
    unsigned long long n = size_of(b, t);
    int sgn = (int)cfact(&b->f, xasprintf("SL_SIGNED(%s)", text));
    if (n == 8 && is_count(b, t))
        return "int";
    if (is_char(r))
        return "u8"; /* text, whichever sign the machine gives it */
    return xasprintf("%c%llu", sgn ? 'i' : 'u', n * 8);
}

enum { AS_PARAM, AS_RESULT, AS_FIELD, AS_CALLBACK };

static const char *struct_name(B *b, CType *r, const char **why);
static const char *type_of(B *b, CType *t, int as, const char **why);

/* extern fn(A, B) -> R */
static const char *fn_type(B *b, CType *f, const char **why) {
    if (f->variadic) {
        *why = "a callback takes '...'";
        return NULL;
    }
    StrBuf s;
    sb_init(&s);
    sb_append(&s, "extern fn(");
    for (int i = 0; i < f->nparams; i++) {
        const char *p = type_of(b, ctype_param(b->h, f->params[i]), AS_CALLBACK,
                                why);
        if (!p)
            return NULL;
        sb_append(&s, i ? ", " : "");
        sb_append(&s, p);
    }
    sb_append(&s, ")");
    if (!is_named(resolve(b, f->of), "void")) {
        const char *r = type_of(b, f->of, AS_CALLBACK, why);
        if (!r)
            return NULL;
        sb_append(&s, " -> ");
        sb_append(&s, r);
    }
    return s.data;
}

/* What slang calls C's `t`, or NULL with *why. */
static const char *type_of(B *b, CType *t, int as, const char **why) {
    const char *n = number(b, t);
    if (n)
        return n;
    CType *r = resolve(b, t);
    if (r->kind == CT_PTR) {
        CType *to = resolve(b, r->of);
        if (to->kind == CT_FN)
            return fn_type(b, to, why);
        if (is_char(to)) {
            /* one that is not const is a buffer, or for the caller to free */
            int text = r->of->is_const || to->is_const;
            if (text && as == AS_PARAM)
                return "str";
            if (text && as == AS_RESULT)
                return "opt[str]";
            return "rawptr";
        }
        if (is_named(to, "void") || is_named(to, "unsigned char"))
            return "rawptr";
        if (is_record(to)) {
            const char *none, *s = struct_name(b, to, &none);
            return s ? xasprintf("ptr[%s]", s) : "rawptr";
        }
        const char *none, *in = to->kind == CT_ARRAY
                                    ? NULL
                                    : type_of(b, r->of, AS_FIELD, &none);
        return in ? xasprintf("ptr[%s]", in) : "rawptr";
    }
    if (is_record(r)) {
        const char *s = struct_name(b, r, why);
        return s;
    }
    *why = xasprintf("slang has no type for '%s'", ctype_text(b->h, t, ""));
    return NULL;
}

/* ---- structs ---- */

typedef struct {
    char *type;
    unsigned long long size, align;
} Field;

/* A field's type: also arrays, and a union as bytes of its size. */
static int field_type(B *b, CType *t, const char *expr, Field *f,
                      const char **why) {
    CType *r = resolve(b, t);
    f->size = cfact(&b->f, xasprintf("sizeof(%s)", expr));
    f->align = cfact(&b->f, xasprintf("_Alignof(__typeof__(%s))", expr));
    if (r->kind == CT_ARRAY) {
        Field e;
        if (!field_type(b, r->of, xasprintf("(%s)[0]", expr), &e, why))
            return 0;
        if (b->f.asked && !f->size) {
            *why = "it ends in an array with no length";
            return 0;
        }
        f->type = xasprintf("[%s; %llu]", e.type,
                            e.size ? f->size / e.size : 0);
        return 1;
    }
    const char *none, *s = is_record(r) ? struct_name(b, r, &none)
                                        : type_of(b, t, AS_FIELD, why);
    if (!s && is_record(r)) {
        /* bytes in the largest units its alignment allows, so that slang
           puts it where C does */
        unsigned long long a = f->align ? f->align : 1;
        if (a > 8) {
            *why = "a field is aligned to more than 8 bytes";
            return 0;
        }
        s = xasprintf("[u%llu; %llu]", a * 8, f->size / a);
    }
    f->type = (char *)s;
    return s != NULL;
}

/* The struct's fields as slang writes them, or NULL with *why. */
static char *struct_body(B *b, CStruct *s, const char **why) {
    StrBuf out;
    sb_init(&out);
    unsigned long long at = 0, most = 1;
    const char *c = s->alias ? s->alias : s->name;
    for (int i = 0; i < s->nfields; i++) {
        CField *f = &s->fields[i];
        if (!f->name || f->bits) {
            *why = f->bits ? "it has bitfields" : "it has an unnamed member";
            return NULL;
        }
        Field t = {NULL, 0, 0};
        if (!field_type(b, f->type, xasprintf("((%s *)0)->%s", c, f->name), &t,
                        why))
            return NULL;
        unsigned long long off =
            cfact(&b->f, xasprintf("offsetof(%s, %s)", c, f->name));
        if (b->f.asked) {
            unsigned long long a = t.align ? t.align : 1;
            at = (at + a - 1) / a * a;
            if (at != off) {
                *why = "its fields are packed or aligned in a way of their own";
                return NULL;
            }
            at += t.size;
            most = a > most ? a : most;
        }
        int same = name_ok(f->name);
        sb_append(&out, xasprintf("    %s%s: %s%s,\n", f->name, same ? "" : "_",
                                  t.type,
                                  same ? "" : xasprintf(" `c:\"%s\"`",
                                                        f->name)));
    }
    unsigned long long whole = cfact(&b->f, xasprintf("sizeof(%s)", c));
    if (b->f.asked && (at + most - 1) / most * most != whole) {
        *why = "its fields are packed or aligned in a way of their own";
        return NULL;
    }
    return out.data;
}

/* The slang name of the struct `r` names, or NULL with *why. */
static const char *struct_name(B *b, CType *r, const char **why) {
    CStruct *s = cheader_struct(b->h, r->name);
    if (!s || !s->nfields) {
        *why = xasprintf("the header does not say what is in '%s'",
                         ctype_text(b->h, r, ""));
        return NULL;
    }
    if (!strncmp(s->name, "union ", 6)) {
        *why = "slang has no unions";
        return NULL;
    }
    int i = (int)(s - b->h->structs);
    if (!b->state[i]) {
        b->state[i] = 1;
        const char *base = s->alias ? s->alias : strchr(s->name, ' ') + 1;
        const char *bad = NULL;
        char *name = NULL;
        if (*base == '@') {
            bad = "it has no name";
        } else {
            name = xstrdup(base);
            /* `struct stat` beside stat(), or a struct named by a keyword */
            if (!name_ok(name) || cdecls_find(&b->h->fns, name))
                name[0] = (char)toupper((unsigned char)name[0]);
            if (!name_ok(name) || cdecls_find(&b->h->fns, name))
                name = xasprintf("%s_t", name);
        }
        b->structs[i] = name; /* set first: it may point to itself */
        if (!bad && !struct_body(b, s, &bad))
            b->structs[i] = NULL;
        b->why[i] = bad;
        b->state[i] = 2;
    }
    *why = b->why[i] ? xasprintf("'%s': %s", ctype_text(b->h, r, ""), b->why[i])
                     : NULL;
    return b->structs[i];
}

/* ---- writing ---- */

/* Is it declared by this header, and not by one it uses? */
static int is_ours(B *b, const char *file) {
    if (!strcmp(file, b->path))
        return 1;
    /* one that only includes others, as stdio.h does on a Mac */
    for (int i = 0; b->empty && i < b->h->nuses; i++)
        if (!strcmp(file, b->h->uses[i]))
            return 1;
    size_t n = strlen(b->dir);
    return n && !strncmp(file, b->dir, n) && file[n] == '/';
}

static char *struct_text(B *b, int i) {
    CStruct *s = &b->h->structs[i];
    const char *why = NULL;
    CType r;
    memset(&r, 0, sizeof(r));
    r.kind = CT_NAME;
    r.name = s->name;
    const char *name = struct_name(b, &r, &why);
    if (!name)
        return NULL;
    const char *c = s->alias ? s->alias : s->name;
    return xasprintf("pub extern struct %s%s {\n%s}\n", name,
                     strcmp(name, c) ? xasprintf(" `c:\"%s\"`", c) : "",
                     struct_body(b, s, &why));
}

static char *fn_text(B *b, CDecl *d) {
    CType *f = d->type;
    const char *why = NULL;
    if (f->variadic)
        why = "it takes '...'; call it from a C file: link \"./shim.c\"";
    else if (!name_ok(d->name))
        why = "slang has a function or word of that name; call it from a C "
              "file: link \"./shim.c\"";
    StrBuf s;
    sb_init(&s);
    sb_append(&s, xasprintf("pub extern fn %s(", d->name));
    for (int i = 0; i < f->nparams && !why; i++) {
        const char *t = type_of(b, ctype_param(b->h, f->params[i]), AS_PARAM,
                                &why);
        if (!t)
            break;
        char *n = local_name(f->pnames[i], i);
        for (int k = 0; k < i; k++)
            if (f->pnames[k] && f->pnames[i] &&
                !strcmp(f->pnames[k], f->pnames[i]))
                n = local_name(NULL, i);
        sb_append(&s, xasprintf("%s%s: %s", i ? ", " : "", n, t));
        why = NULL;
    }
    const char *t = NULL;
    if (!why && !is_named(resolve(b, f->of), "void"))
        t = type_of(b, f->of, AS_RESULT, &why);
    if (why)
        return xasprintf("// not here: %s, since %s\n", d->name, why);
    sb_append(&s, ")");
    if (t)
        sb_append(&s, xasprintf(" -> %s", t));
    sb_append(&s, ";\n");
    return s.data;
}

/* A constant's value: an integer, a string or a plain float. */
static char *const_text(B *b, const char *name, const char *body) {
    if (body) {
        while (isspace((unsigned char)*body))
            body++;
        size_t n = strlen(body);
        if (!n)
            return NULL;
        if (body[0] == '"' && strchr(body + 1, '"') == body + n - 1 &&
            !strpbrk(body, "\\$")) /* one string, nothing to translate */
            return xasprintf("pub let %s = %s;\n", name, body);
        if (isdigit((unsigned char)body[0]) && strchr(body, '.') &&
            strspn(body, "0123456789.") == n)
            return xasprintf("pub let %s = %s;\n", name, body);
    }
    char *is_int = xasprintf(
        "_Generic((%s), char: 1, signed char: 1, unsigned char: 1, short: 1, "
        "unsigned short: 1, int: 1, unsigned: 1, long: 1, unsigned long: 1, "
        "long long: 1, unsigned long long: 1, default: 0)", name);
    unsigned long long ok = cfact(&b->f, is_int);
    if (!ok) /* or not asked yet */
        return NULL;
    char *q = xasprintf("(%s)", name);
    unsigned long long v = cfact(&b->f, q);
    unsigned long long neg = cfact(&b->f, xasprintf("((%s) < 0)", name));
    for (int i = 0; i < b->f.n; i++)
        if (b->f.failed[i] && !strcmp(b->f.exprs[i], q))
            return NULL; /* it names a variable, or a value cast to int */
    if ((!neg && v >> 63) || v == 1ULL << 63)
        return NULL;
    return xasprintf("pub let %s = %lld;\n", name, (long long)v);
}

typedef struct {
    char **s;
    int n;
} Names;

static int seen_name(Names *n, const char *s) {
    for (int i = 0; i < n->n; i++)
        if (!strcmp(n->s[i], s))
            return 1;
    n->s = (char **)xrealloc(n->s, (size_t)(n->n + 1) * sizeof(char *));
    n->s[n->n++] = (char *)s;
    return 0;
}

static void add(StrBuf *s, const char *text) {
    if (text)
        sb_append(s, text);
}

/* Everything after the include line. Run to note what to ask the compiler,
 * and at the end with the answers. */
static char *bind_text(B *b) {
    CHeader *h = b->h;
    size_t n = (size_t)h->nstructs + 1;
    b->structs = (char **)xmalloc(n * sizeof(char *));
    b->why = (const char **)xmalloc(n * sizeof(char *));
    b->state = (int *)xmalloc(n * sizeof(int));
    memset(b->structs, 0, n * sizeof(char *));
    memset(b->why, 0, n * sizeof(char *));
    memset(b->state, 0, n * sizeof(int));

    Names seen = {NULL, 0};
    StrBuf consts, structs, fns, out;
    sb_init(&consts);
    sb_init(&structs);
    sb_init(&fns);
    sb_init(&out);
    for (int i = 0; i < h->fns.n; i++) {
        CDecl *d = &h->fns.items[i];
        if (is_ours(b, d->file) && !d->is_static && d->name[0] != '_' &&
            !seen_name(&seen, d->name))
            add(&fns, fn_text(b, d));
    }
    for (int i = 0; i < h->enumerators.n; i++) {
        CDecl *d = &h->enumerators.items[i];
        if (is_ours(b, d->file) && name_ok(d->name) && d->name[0] != '_' &&
            !seen_name(&seen, d->name))
            add(&consts, const_text(b, d->name, NULL));
    }
    for (int i = 0; i < h->macros.n; i++) {
        CDecl *d = &h->macros.items[i];
        if (is_ours(b, d->file) && name_ok(d->name) && d->name[0] != '_' &&
            !seen_name(&seen, d->name))
            add(&consts, const_text(b, d->name, d->text));
    }
    /* this header's structs, and any other that something here uses: all of
       them are looked at before any is written, since one may need another */
    for (int i = 0; i < h->nstructs; i++) {
        CStruct *s = &h->structs[i];
        const char *base = s->alias ? s->alias : strchr(s->name, ' ') + 1;
        if (is_ours(b, s->file) && *base != '_')
            struct_text(b, i);
    }
    for (int i = 0; i < h->nstructs; i++)
        if (b->state[i])
            add(&structs, struct_text(b, i));
    const char *sep = "";
    StrBuf *parts[] = {&consts, &structs, &fns};
    for (int i = 0; i < 3; i++)
        if (parts[i]->len) {
            sb_append(&out, sep);
            sb_append(&out, parts[i]->data);
            sep = "\n";
        }
    return out.data;
}

static int usage(void) {
    fputs("usage: slangc bind <header.h> [-o file.sl] [--link lib]\n"
          "  writes the slang declarations for a C header: its functions,\n"
          "  structs and constants. <header.h> is one the C compiler finds\n"
          "  (sqlite3.h), or ./file.h.\n", stderr);
    return 1;
}

int cmd_bind(int argc, char **argv) {
    const char *header = NULL, *out = NULL;
    StrBuf links;
    sb_init(&links);
    for (int i = 2; i < argc; i++) {
        if (!strcmp(argv[i], "-o") && i + 1 < argc)
            out = argv[++i];
        else if (!strcmp(argv[i], "--link") && i + 1 < argc)
            sb_append(&links, xasprintf("link \"%s\";\n", argv[++i]));
        else if (argv[i][0] == '-' || header)
            return usage();
        else
            header = argv[i];
    }
    if (!header || strpbrk(header, "\"<>\\\n"))
        return usage();

    /* a file here is beside the .sl file, when that is written here too */
    int local = !strncmp(header, "./", 2);
    char *lines = local ? xasprintf("#include \"%s/%s\"\n",
                                    getcwd(NULL, 0), header + 2)
                        : xasprintf("#include <%s>\n", header);
    if (local && out && strchr(out, '/') && strncmp(out, "./", 2)) {
        fprintf(stderr, "slangc bind: write %s beside the header: a ./ path in "
                        "'include' is relative to the .sl file\n", out);
        return 1;
    }
    char *said;
    B b;
    memset(&b, 0, sizeof(b));
    b.h = cheader_read(lines, &said);
    if (!b.h) {
        fprintf(stderr, "slangc bind: cannot read %s:\n%s", header, said);
        return 1;
    }
    b.path = b.h->first_file ? b.h->first_file : "";
    /* SDL2/SDL.h is mostly the other files in SDL2 */
    char *dir = xstrdup(b.path);
    char *slash = strrchr(dir, '/');
    if (slash)
        *slash = '\0';
    char *base = strrchr(dir, '/');
    b.dir = slash && !local && base && strcmp(base, "/include") &&
                    !strstr(header, "sys/")
                ? dir
                : "";

    b.empty = 1;
    for (int i = 0; i < b.h->fns.n; i++)
        if (is_ours(&(B){.h = b.h, .path = b.path, .dir = b.dir},
                    b.h->fns.items[i].file))
            b.empty = 0;

    /* twice: which macros are integers, and then their values */
    for (int i = 0; i < 2; i++) {
        b.f.asked = 0;
        bind_text(&b);
        if (b.f.n && !cfacts_ask(&b.f, lines, &said)) {
            fprintf(stderr, "slangc bind: the C compiler says:\n%s", said);
            return 1;
        }
    }
    b.f.asked = 1;
    char *text = bind_text(&b);
    if (!text) {
        fprintf(stderr, "slangc bind: %s declares nothing slang can use\n",
                header);
        return 1;
    }
    FILE *f = out ? fopen(out, "w") : stdout;
    if (!f) {
        fprintf(stderr, "slangc bind: cannot write %s: %s\n", out,
                strerror(errno));
        return 1;
    }
    fprintf(f,
            "// Written by 'slangc bind %s'. Edit it freely: 'include' has every\n"
            "// build check it against the header. A function that waits (for a\n"
            "// disk, a lock, a network) should be a 'blocking extern fn'.\n"
            "include \"%s\";\n%s\n%s",
            header, header, links.data ? links.data : "",
            text + strspn(text, "\n"));
    if (out)
        fclose(f);
    return 0;
}
