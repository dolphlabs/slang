#include "internal.h"

#include <string.h>

typedef struct {
    char *root;
    char *path;
    char *borrower;
    int mut;
    int line;
} Loan;

typedef struct {
    Loan *items;
    int n;
    int cap;
} LoanSet;

typedef struct {
    CG *cg;
    MirFn *fn;
    LoanSet cur;
    int nlocs;
    unsigned char *live_in;
    unsigned char *live_out;
    int *is_param;
    int *use;
    int *def;
    int *loc_ht;
    int loc_ht_mask;
    int *same;     /* per local: the one before it of the same name, or -1 */
    int cur_scope; /* the scope of what is being looked at */
    int *replaced; /* per parameter: does the body store over it, or part of
                      it? Then it no longer holds what the caller passed */
    int more;      /* `replaced` changed: go round again */
} BK;

/* The path of a loan of a variable that points to an object (a gc struct, a
 * gc box) taken by a reference into that object. The variable's count is
 * what keeps the object, so while the reference is in use the variable must
 * not be stored to; what the object's fields do is their own business. */
#define PIN "@"

/* Who borrows what a reference made and used within one statement does. */
#define USE_BORROWER "_sl_use"
#define RET_BORROWER "_sl_ret"
#define NEW_BORROWER "_sl_new"

static unsigned long long bk_hash(const char *s) {
    unsigned long long h = 1469598103934665603ULL;
    for (const unsigned char *p = (const unsigned char *)s; *p; p++)
        h = (h ^ *p) * 1099511628211ULL;
    return h;
}

static int scope_within(BK *bk, int scope, int outer) {
    while (scope != outer && scope)
        scope = bk->fn->scopes[scope];
    return scope == outer;
}

/* Two locals of one name live in different blocks. loc_key names the one in
 * scope: the name itself if it is the only one, or followed by \x01 and its
 * index. loc_idx takes either form. */
static int loc_idx(BK *bk, const char *name) {
    MirFn *fn = bk->fn;
    const char *at = strchr(name, '\x01');
    if (at)
        return atoi(at + 1);
    int slot = (int)(bk_hash(name) & (unsigned long long)bk->loc_ht_mask);
    for (;; slot = (slot + 1) & bk->loc_ht_mask) {
        int idx = bk->loc_ht[slot];
        if (idx < 0)
            return -1;
        if (strcmp(fn->locals[idx].name, name))
            continue;
        for (int i = idx; i >= 0; i = bk->same[i])
            if (scope_within(bk, bk->cur_scope, fn->locals[i].scope))
                return i;
        return idx;
    }
}

static const char *loc_key(BK *bk, const char *name) {
    int i = loc_idx(bk, name);
    if (i < 0 || strchr(name, '\x01'))
        return name;
    if (bk->same[i] < 0) {
        int last = 1;
        for (int k = i + 1; last && k < bk->nlocs; k++)
            last = bk->same[k] != i;
        if (last)
            return name;
    }
    return xasprintf("%s\x01%d", name, i);
}

/* The name as written. */
static const char *shown(const char *key) {
    size_t n = strcspn(key, "\x01");
    return key[n] ? xasprintf("%.*s", (int)n, key) : key;
}

static const char *local_ty(BK *bk, const char *name) {
    int idx = loc_idx(bk, name);
    return idx >= 0 ? bk->fn->locals[idx].ty : NULL;
}

static int wrap_is_ref(const char *t, int *mut) {
    char *inner;
    TypeWrap w;
    if (!t)
        return 0;
    w = type_wrap(t, &inner);
    if (w == TW_REFMUT) {
        if (mut)
            *mut = 1;
        return 1;
    }
    if (w == TW_REF) {
        if (mut)
            *mut = 0;
        return 1;
    }
    return 0;
}

static int local_is_ref(BK *bk, const char *name) {
    return wrap_is_ref(local_ty(bk, name), NULL);
}

static int skip_gc(BK *bk, const char *name) {
    const char *t = local_ty(bk, name);
    char *inner;
    TypeWrap w;
    if (!t)
        return 0;
    w = type_wrap(t, &inner);
    if (w == TW_GC)
        return 1;
    if (w != TW_NONE)
        return 0;
    return struct_type_is_gc(bk->cg, t);
}

static int name_is_param(BK *bk, const char *name) {
    int i = loc_idx(bk, name);
    return i >= 0 && bk->is_param[i];
}

static int has_loans(BK *bk, const char *name) {
    int i;
    if (!name)
        return 0;
    for (i = 0; i < bk->cur.n; i++) {
        if (bk->cur.items[i].borrower &&
            !strcmp(bk->cur.items[i].borrower, name))
            return 1;
    }
    return 0;
}

static const char *path_of(const char *p) { return p ? p : ""; }

static int path_eq(const char *a, const char *b) {
    return !strcmp(path_of(a), path_of(b));
}

static int path_overlap(const char *a, const char *b) {
    a = path_of(a);
    b = path_of(b);
    while (*a && *b) {
        const char *ae = strchr(a, '.');
        const char *be = strchr(b, '.');
        size_t al = ae ? (size_t)(ae - a) : strlen(a);
        size_t bl = be ? (size_t)(be - b) : strlen(b);
        int astar = al == 1 && a[0] == '*';
        int bstar = bl == 1 && b[0] == '*';
        if (astar || bstar)
            return 1;
        if (al != bl || memcmp(a, b, al))
            return 0;
        a = ae ? ae + 1 : a + al;
        b = be ? be + 1 : b + bl;
    }
    return 1;
}

static char *disp_place(const char *root, const char *path) {
    path = path_of(path);
    root = shown(root);
    if (!path[0])
        return xstrdup(root);
    return xasprintf("%s.%s", root, path);
}

static void ls_add(LoanSet *s, const char *root, const char *path,
                   const char *borrower, int mut, int line) {
    int i;
    path = path_of(path);
    if (!strcmp(path, PIN))
        mut = 0;
    for (i = 0; i < s->n; i++) {
        if (strcmp(s->items[i].root, root) ||
            !path_eq(s->items[i].path, path))
            continue;
        if (s->items[i].borrower && borrower &&
            !strcmp(s->items[i].borrower, borrower) &&
            s->items[i].mut == mut)
            return;
        if (!s->items[i].borrower && !borrower && s->items[i].mut == mut)
            return;
    }
    if (s->n == s->cap) {
        s->cap = s->cap ? s->cap * 2 : 8;
        s->items = (Loan *)xrealloc(s->items, (size_t)s->cap * sizeof(Loan));
    }
    s->items[s->n].root = xstrdup(root);
    s->items[s->n].path = xstrdup(path);
    s->items[s->n].borrower = borrower ? xstrdup(borrower) : NULL;
    s->items[s->n].mut = mut;
    s->items[s->n].line = line;
    s->n++;
}

static void ls_kill_borrower(LoanSet *s, const char *name) {
    int i = 0;
    if (!name)
        return;
    while (i < s->n) {
        if (s->items[i].borrower && !strcmp(s->items[i].borrower, name)) {
            s->items[i] = s->items[s->n - 1];
            s->n--;
            continue;
        }
        i++;
    }
}

static void ls_kill_temps(LoanSet *s) {
    int i = 0;
    while (i < s->n) {
        if (!s->items[i].borrower ||
            !strcmp(s->items[i].borrower, USE_BORROWER)) {
            s->items[i] = s->items[s->n - 1];
            s->n--;
            continue;
        }
        i++;
    }
}

static void ls_clone_into(LoanSet *dst, const LoanSet *src) {
    int i;
    dst->n = 0;
    for (i = 0; i < src->n; i++)
        ls_add(dst, src->items[i].root, src->items[i].path,
               src->items[i].borrower, src->items[i].mut, src->items[i].line);
}

static void ls_union(LoanSet *dst, const LoanSet *src) {
    int i;
    for (i = 0; i < src->n; i++)
        ls_add(dst, src->items[i].root, src->items[i].path,
               src->items[i].borrower, src->items[i].mut, src->items[i].line);
}

static int ls_eq(const LoanSet *a, const LoanSet *b) {
    int i, j;
    if (a->n != b->n)
        return 0;
    for (i = 0; i < a->n; i++) {
        int found = 0;
        for (j = 0; j < b->n; j++) {
            if (strcmp(a->items[i].root, b->items[j].root))
                continue;
            if (!path_eq(a->items[i].path, b->items[j].path))
                continue;
            if (a->items[i].mut != b->items[j].mut)
                continue;
            if (!a->items[i].borrower && !b->items[j].borrower) {
                found = 1;
                break;
            }
            if (a->items[i].borrower && b->items[j].borrower &&
                !strcmp(a->items[i].borrower, b->items[j].borrower)) {
                found = 1;
                break;
            }
        }
        if (!found)
            return 0;
    }
    return 1;
}

static void check_borrow(BK *bk, const char *root, const char *path, int mut,
                         int line) {
    int i;
    char *here;
    if (!root || (*path_of(path) && skip_gc(bk, root)))
        return;
    here = disp_place(root, path);
    for (i = 0; i < bk->cur.n; i++) {
        Loan *l = &bk->cur.items[i];
        if (strcmp(l->root, root) || !path_overlap(l->path, path))
            continue;
        if (mut && l->mut)
            cg_error(line, "cannot borrow '%s' as mutable more than once",
                     here);
        if (mut && !l->mut)
            cg_error(line,
                     "cannot borrow '%s' as mutable because it is also "
                     "borrowed as immutable",
                     here);
        if (!mut && l->mut)
            cg_error(line,
                     "cannot borrow '%s' as immutable because it is also "
                     "borrowed as mutable",
                     here);
    }
}

static void param_replaced(BK *bk, const char *root) {
    int i = loc_idx(bk, root);
    if (i < 0 || !bk->is_param[i] || bk->replaced[i])
        return;
    bk->replaced[i] = 1;
    bk->more = 1;
}

static void check_write(BK *bk, const char *root, const char *path, int line) {
    int i;
    if (!root || (*path_of(path) && skip_gc(bk, root)))
        return;
    param_replaced(bk, root);
    for (i = 0; i < bk->cur.n; i++) {
        Loan *l = &bk->cur.items[i];
        if (strcmp(l->root, root) || !path_overlap(l->path, path))
            continue;
        cg_error(line, "cannot assign to '%s' because it is borrowed",
                 disp_place(root, path));
    }
}

static void check_read(BK *bk, const char *root, const char *path, int moving,
                       int line) {
    int i;
    if (!root || skip_gc(bk, root))
        return;
    for (i = 0; i < bk->cur.n; i++) {
        Loan *l = &bk->cur.items[i];
        if (strcmp(l->root, root) || !path_overlap(l->path, path))
            continue;
        if (moving)
            cg_error(line, "cannot move '%s' because it is borrowed",
                     disp_place(root, path));
        if (l->mut)
            cg_error(line, "cannot use '%s' because it is mutably borrowed",
                     disp_place(root, path));
    }
}

static const char *place_ty(BK *bk, MirPlace *p) {
    CG *cg = bk->cg;
    if (!p)
        return NULL;
    switch (p->kind) {
    case MP_LOCAL:
        return local_ty(bk, p->as.local);
    case MP_FIELD: {
        const char *bt = place_ty(bk, p->as.field.base);
        StructDef *sd = bt ? struct_of_type(cg, bt) : NULL;
        if (!sd)
            return NULL;
        for (int i = 0; i < sd->nfields; i++) {
            if (!strcmp(sd->fields[i], p->as.field.field))
                return sd->ftypes[i];
        }
        return NULL;
    }
    case MP_DEREF: {
        const char *bt = place_ty(bk, p->as.deref);
        char *inner = NULL;
        if (!bt)
            return NULL;
        if (type_wrap(bt, &inner) != TW_NONE) {
            const char *r = xstrdup(inner);
            free(inner);
            return r;
        }
        free(inner);
        return bt;
    }
    case MP_INDEX: {
        const char *bt = place_ty(bk, p->as.index.base);
        if (!bt)
            return NULL;
        if (is_arr(bt))
            return arr_elem(bt);
        if (is_fixed(bt))
            return fixed_parts(bt, NULL);
        if (is_map(bt)) {
            char *mk = NULL, *mv = NULL;
            map_kv(bt, &mk, &mv);
            return mv;
        }
        return NULL;
    }
    }
    return NULL;
}

static const char *place_base(BK *bk, MirPlace *p) {
    if (!p)
        return NULL;
    switch (p->kind) {
    case MP_LOCAL:
        return loc_key(bk, p->as.local);
    case MP_FIELD:
        return place_base(bk, p->as.field.base);
    case MP_DEREF:
        return place_base(bk, p->as.deref);
    case MP_INDEX:
        return place_base(bk, p->as.index.base);
    }
    return NULL;
}

static int place_deep(MirPlace *p) {
    return p && p->kind != MP_LOCAL;
}

static void path_push(char *buf, size_t cap, const char *seg) {
    size_t n = strlen(buf);
    if (!n) {
        snprintf(buf, cap, "%s", seg);
        return;
    }
    snprintf(buf + n, cap - n, ".%s", seg);
}

static void fill_path(MirPlace *p, const char **root, char *buf, size_t cap) {
    if (!p)
        return;
    switch (p->kind) {
    case MP_LOCAL:
        *root = p->as.local;
        return;
    case MP_FIELD:
        fill_path(p->as.field.base, root, buf, cap);
        path_push(buf, cap, p->as.field.field);
        return;
    case MP_DEREF:
        fill_path(p->as.deref, root, buf, cap);
        return;
    case MP_INDEX:
        fill_path(p->as.index.base, root, buf, cap);
        path_push(buf, cap, "*");
        return;
    }
}

static char *fields_of(MirPlace *p) {
    const char *root = NULL;
    char buf[256];
    buf[0] = '\0';
    fill_path(p, &root, buf, sizeof(buf));
    return xstrdup(buf);
}

static void access_place(BK *bk, MirPlace *p, int write, int moving, int line) {
    const char *base = place_base(bk, p);
    char *path;
    if (!base)
        return;
    if (local_is_ref(bk, base) && (place_deep(p) || !write))
        return;
    path = fields_of(p);
    if (write)
        check_write(bk, base, path, line);
    else
        check_read(bk, base, path, moving, line);
}

static void copy_loans(BK *bk, const char *src, const char *dest, int mut,
                       int line) {
    (void)line;
    int i, n, found = 0;
    if (!src)
        return;
    n = bk->cur.n;
    for (i = 0; i < n; i++) {
        Loan *l = &bk->cur.items[i];
        if (!l->borrower || strcmp(l->borrower, src))
            continue;
        found = 1;
        ls_add(&bk->cur, l->root, l->path, dest, mut || l->mut, line);
    }
    if (!found && local_is_ref(bk, src)) {
        int sm = 0;
        wrap_is_ref(local_ty(bk, src), &sm);
        ls_add(&bk->cur, src, "", dest, mut || sm, line);
    }
}

static const char *place_shared_ref_base(BK *bk, MirPlace *p) {
    if (!p || !place_deep(p))
        return NULL;
    while (p) {
        if (p->kind == MP_LOCAL)
            return NULL;
        MirPlace *base = NULL;
        if (p->kind == MP_FIELD)
            base = p->as.field.base;
        else if (p->kind == MP_DEREF)
            base = p->as.deref;
        else if (p->kind == MP_INDEX)
            base = p->as.index.base;
        if (!base)
            return NULL;
        const char *bt = place_ty(bk, base);
        if (!bt)
            return NULL;
        char *bi = NULL;
        TypeWrap bw = type_wrap(bt, &bi);
        free(bi);
        if (bw == TW_REF)
            return bt;
        if (bw == TW_GC || bw == TW_REFMUT ||
            (bw == TW_NONE && struct_type_is_gc(bk->cg, bt)))
            return NULL;
        p = base;
    }
    return NULL;
}

static char *place_text(MirPlace *p) {
    switch (p->kind) {
    case MP_LOCAL:
        return xstrdup(p->as.local);
    case MP_FIELD:
        return xasprintf("%s.%s", place_text(p->as.field.base),
                         p->as.field.field);
    case MP_DEREF:
        return xasprintf("*%s", place_text(p->as.deref));
    case MP_INDEX: {
        Expr *i = p->as.index.index;
        char *b = place_text(p->as.index.base);
        if (i && i->kind == EX_IDENT)
            return xasprintf("%s[%s]", b, i->as.ident.name);
        if (i && i->kind == EX_INT)
            return xasprintf("%s[%lld]", b, (long long)i->as.int_lit.value);
        return xasprintf("%s[i]", b);
    }
    }
    return NULL;
}

static int is_object(BK *bk, const char *t) {
    char *inner = NULL;
    return t && (type_wrap(t, &inner) == TW_GC || struct_type_is_gc(bk->cg, t));
}

/* Is the variable or field at `p` one that only this function can store to,
 * so that an object it holds stays while nothing here replaces it? A local
 * is, and so is what a caller lent as a shared reference to an object: the
 * call holds that. A field of an object, an element of a list and what is
 * behind any other reference are not: code that reaches them another way may
 * store there and free what they held. `ret`: the reference is returned at
 * once, so nothing runs that could.
 *
 * *bad is set to a place `p` reads an object out of that is not. */
static int place_owned(BK *bk, MirPlace *p, int ret, MirPlace **bad) {
    MirPlace *b;
    const char *t;
    char *in = NULL;
    int owned, deref = p->kind == MP_DEREF;
    switch (p->kind) {
    case MP_FIELD:
        b = p->as.field.base;
        break;
    case MP_DEREF:
        b = p->as.deref;
        break;
    case MP_INDEX:
        b = p->as.index.base;
        break;
    default:
        return 1;
    }
    owned = place_owned(bk, b, ret, bad);
    t = place_ty(bk, b);
    if (!t)
        return owned;
    switch (type_wrap(t, &in)) {
    case TW_REF:
        t = in;
        owned = is_object(bk, t);
        if (deref)
            return owned;
        break;
    case TW_REFMUT:
        t = in;
        owned = ret && is_object(bk, t);
        if (deref)
            return owned;
        break;
    case TW_RAW:
    case TW_RAWMUT:
    case TW_PTR:
        return 1; /* unsafe code's to get right */
    case TW_OWN:
        t = in;
        if (deref)
            return owned;
        break;
    default:
        break;
    }
    if (is_object(bk, t)) {
        if (deref && struct_type_is_gc(bk->cg, t))
            return owned;
        if (!owned && !*bad) {
            *bad = b;
            if (wrap_is_ref(place_ty(bk, b), NULL)) {
                MirPlace *d = (MirPlace *)xmalloc(sizeof *d);
                memset(d, 0, sizeof *d);
                d->kind = MP_DEREF;
                d->as.deref = b;
                *bad = d;
            }
        }
        return 0;
    }
    return p->kind == MP_INDEX ? 0 : owned;
}

static void refuse_ref(const char *what, int ret, int line) {
    if (ret)
        cg_error(line,
                 "cannot return a reference into '%s': other code can "
                 "replace it, which frees what the reference points to; "
                 "return '%s' itself, or a copy of what is needed",
                 what, what);
    cg_error(line,
             "cannot keep a reference into '%s': other code can replace it, "
             "which frees what the reference points to; bind it to a "
             "variable first (`let v = %s;`) and borrow from that",
             what, what);
}

static void refuse_tmp(int ret, int line) {
    if (ret)
        cg_error(line,
                 "cannot return a reference into a temporary: it is gone "
                 "when the function returns");
    cg_error(line,
             "cannot keep a reference into a temporary: it is freed while "
             "the reference is in use; bind it to a variable first (`let v "
             "= ...;`) and borrow from that");
}

static int is_ret(const char *dest) {
    return dest && !strcmp(dest, RET_BORROWER);
}

/* `dest` keeps a reference to `p`: refuse it if what holds the object `p`
 * is in could go meanwhile. */
static void check_kept(BK *bk, MirPlace *p, const char *dest, int line) {
    MirPlace *bad = NULL;
    const char *base = place_base(bk, p);
    if (!base || loc_idx(bk, base) < 0)
        return;
    int owned = place_owned(bk, p, is_ret(dest), &bad);
    /* a reference to a variable that names an object is one to the object,
       as far as whoever is given it can tell. A deferred call's receiver is
       read when it runs, so it is not. */
    if (!bad && !owned && is_object(bk, place_ty(bk, p)) &&
        strncmp(dest, "_def_", 5))
        bad = p;
    if (bad)
        refuse_ref(place_text(bad), is_ret(dest), line);
}

/* The loan `dest` holds for a reference to `p`, or into the object there. */
static void add_loan(BK *bk, MirPlace *p, int into, int mut, const char *dest,
                     int line) {
    const char *base = place_base(bk, p);
    int deep = place_deep(p);
    if (skip_gc(bk, base)) {
        if (into || deep)
            ls_add(&bk->cur, base, PIN, dest, 0, line);
        else
            ls_add(&bk->cur, base, "", dest, mut, line);
        return;
    }
    ls_add(&bk->cur, base, fields_of(p), dest, mut, line);
}

static void borrow_place(BK *bk, MirPlace *p, int mut, const char *dest,
                         int line) {
    const char *base = place_base(bk, p);
    char *path;
    if (!base)
        return;
    if (mut) {
        const char *sref = place_shared_ref_base(bk, p);
        if (sref)
            cg_error(line,
                     "cannot borrow '%s' as mutable through a shared "
                     "reference of type %s: declare the reference as '&mut' "
                     "instead",
                     disp_place(base, fields_of(p)), sref);
    }
    if (dest)
        check_kept(bk, p, dest, line);
    if (local_is_ref(bk, base)) {
        copy_loans(bk, base, dest, mut, line);
        return;
    }
    /* a reference into an object given to a call: the call holds it */
    if (!dest && place_deep(p) && skip_gc(bk, base))
        return;
    path = fields_of(p);
    check_borrow(bk, base, path, mut, line);
    if (mut && (!place_deep(p) || !skip_gc(bk, base)))
        param_replaced(bk, base);
    add_loan(bk, p, 0, mut, dest, line);
}

static void mark_name(BK *bk, const char *name, int isdef) {
    int i = loc_idx(bk, name);
    if (i < 0)
        return;
    if (isdef)
        bk->def[i] = 1;
    else
        bk->use[i] = 1;
}

static void mark_place(BK *bk, MirPlace *p, int isdef) {
    const char *base;
    if (!p)
        return;
    base = place_base(bk, p);
    if (!base)
        return;
    if (isdef && !place_deep(p))
        mark_name(bk, base, 1);
    else
        mark_name(bk, base, 0);
}

static void mark_expr(BK *bk, CG *cg, Expr *e);

static void mark_ident(BK *bk, CG *cg, const char *name) {
    char *left, *right;
    if (split_dotted(name, &left, &right) && !import_try(cg, left))
        mark_name(bk, left, 0);
    else if (!strchr(name, '.'))
        mark_name(bk, name, 0);
}

static void mark_expr(BK *bk, CG *cg, Expr *e) {
    int i;
    if (!e)
        return;
    switch (e->kind) {
    case EX_IDENT:
        mark_ident(bk, cg, e->as.ident.name);
        return;
    case EX_FIELD:
        mark_expr(bk, cg, e->as.field.base);
        return;
    case EX_UNARY:
        mark_expr(bk, cg, e->as.unary.operand);
        return;
    case EX_BINARY:
        mark_expr(bk, cg, e->as.binary.lhs);
        mark_expr(bk, cg, e->as.binary.rhs);
        return;
    case EX_SPAWN:
        mark_expr(bk, cg, e->as.spawn.call);
        return;
    case EX_CALL:
        mark_ident(bk, cg, e->as.call.name);
        mark_expr(bk, cg, e->as.call.callee);
        for (i = 0; i < e->as.call.nargs; i++)
            mark_expr(bk, cg, e->as.call.args[i]);
        return;
    case EX_METHOD:
        mark_expr(bk, cg, e->as.method.recv);
        for (i = 0; i < e->as.method.nargs; i++)
            mark_expr(bk, cg, e->as.method.args[i]);
        return;
    case EX_CAST:
        mark_expr(bk, cg, e->as.cast.operand);
        return;
    case EX_INDEX:
        mark_expr(bk, cg, e->as.index.base);
        mark_expr(bk, cg, e->as.index.index);
        return;
    case EX_SLICE:
        mark_expr(bk, cg, e->as.slice.base);
        mark_expr(bk, cg, e->as.slice.start);
        mark_expr(bk, cg, e->as.slice.end);
        return;
    case EX_LIST:
        for (i = 0; i < e->as.list.nelems; i++)
            mark_expr(bk, cg, e->as.list.elems[i]);
        return;
    case EX_MAPLIT:
        for (i = 0; i < e->as.maplit.npairs; i++) {
            mark_expr(bk, cg, e->as.maplit.keys[i]);
            mark_expr(bk, cg, e->as.maplit.vals[i]);
        }
        return;
    case EX_STRUCTLIT:
        for (i = 0; i < e->as.structlit.nfields; i++)
            mark_expr(bk, cg, e->as.structlit.vals[i]);
        return;
    case EX_SWITCH:
        /* No definitions inside: the scrutinee, labels, and arm
         * values only read. Nothing to mark. */
        return;
    default:
        return;
    }
}

static void mark_rvalue(BK *bk, MirRvalue *r) {
    if (!r)
        return;
    switch (r->kind) {
    case MR_USE:
    case MR_REF:
    case MR_REFMUT:
        mark_place(bk, r->place, 0);
        return;
    case MR_EXPR:
        mark_expr(bk, bk->cg, r->expr);
        return;
    }
}

static void mark_stmt(BK *bk, MirStmt *s) {
    memset(bk->use, 0, (size_t)bk->nlocs * sizeof(int));
    memset(bk->def, 0, (size_t)bk->nlocs * sizeof(int));
    bk->cur_scope = s->scope;
    if (s->dest)
        mark_place(bk, s->dest, 1);
    mark_rvalue(bk, s->src);
}

static void mark_term(BK *bk, MirTerm *t) {
    memset(bk->use, 0, (size_t)bk->nlocs * sizeof(int));
    memset(bk->def, 0, (size_t)bk->nlocs * sizeof(int));
    bk->cur_scope = t->scope;
    if (t->kind == MT_FOR_IN) {
        mark_name(bk, t->name, 1);
        if (t->name2)
            mark_name(bk, t->name2, 1);
    }
    if (t->cond)
        mark_place(bk, t->cond, 0);
    mark_rvalue(bk, t->ret);
    mark_rvalue(bk, t->iter);
}

static void bits_or(unsigned char *dst, const unsigned char *src, int n) {
    int i;
    for (i = 0; i < n; i++)
        dst[i] = (unsigned char)(dst[i] | src[i]);
}

static int bits_eq(const unsigned char *a, const unsigned char *b, int n) {
    return memcmp(a, b, (size_t)n) == 0;
}

static void add_succ(int *succs, int *n, int cap, int t) {
    int i;
    if (t < 0)
        return;
    for (i = 0; i < *n; i++)
        if (succs[i] == t)
            return;
    if (*n < cap)
        succs[(*n)++] = t;
}

static int term_succs(MirTerm *t, int *succs, int cap) {
    int n = 0;
    switch (t->kind) {
    case MT_GOTO:
        add_succ(succs, &n, cap, t->target);
        break;
    case MT_IF:
    case MT_FOR_IN:
        add_succ(succs, &n, cap, t->then_bb);
        add_succ(succs, &n, cap, t->else_bb);
        break;
    default:
        break;
    }
    return n;
}

static void compute_liveness(BK *bk) {
    MirFn *fn = bk->fn;
    int nbb = fn->nblocks;
    int nl = bk->nlocs;
    unsigned char *tmp;
    int changed, b, i, s, ns;
    int succs[8];
    if (nl == 0)
        return;
    bk->live_in = (unsigned char *)xmalloc((size_t)nbb * (size_t)nl);
    bk->live_out = (unsigned char *)xmalloc((size_t)nbb * (size_t)nl);
    memset(bk->live_in, 0, (size_t)nbb * (size_t)nl);
    memset(bk->live_out, 0, (size_t)nbb * (size_t)nl);
    tmp = (unsigned char *)xmalloc((size_t)nl);
    changed = 1;
    while (changed) {
        changed = 0;
        for (b = nbb - 1; b >= 0; b--) {
            MirBlock *bb = &fn->blocks[b];
            ns = term_succs(&bb->term, succs, 8);
            memset(tmp, 0, (size_t)nl);
            for (s = 0; s < ns; s++)
                bits_or(tmp, bk->live_in + succs[s] * nl, nl);
            if (!bits_eq(tmp, bk->live_out + b * nl, nl)) {
                memcpy(bk->live_out + b * nl, tmp, (size_t)nl);
                changed = 1;
            }
            mark_term(bk, &bb->term);
            for (i = 0; i < nl; i++) {
                if (bk->def[i])
                    tmp[i] = 0;
                if (bk->use[i])
                    tmp[i] = 1;
            }
            for (i = bb->nstmts - 1; i >= 0; i--) {
                mark_stmt(bk, bb->stmts[i]);
                for (s = 0; s < nl; s++) {
                    if (bk->def[s])
                        tmp[s] = 0;
                    if (bk->use[s])
                        tmp[s] = 1;
                }
            }
            if (!bits_eq(tmp, bk->live_in + b * nl, nl)) {
                memcpy(bk->live_in + b * nl, tmp, (size_t)nl);
                changed = 1;
            }
        }
    }
    free(tmp);
}

static void kill_dead(BK *bk, int bbi, int after) {
    MirBlock *bb = &bk->fn->blocks[bbi];
    unsigned char *bits;
    int i, s, nl = bk->nlocs;
    if (nl == 0) {
        ls_kill_temps(&bk->cur);
        return;
    }
    bits = (unsigned char *)xmalloc((size_t)nl);
    memcpy(bits, bk->live_out + bbi * nl, (size_t)nl);
    mark_term(bk, &bb->term);
    for (i = 0; i < nl; i++) {
        if (bk->def[i])
            bits[i] = 0;
        if (bk->use[i])
            bits[i] = 1;
    }
    for (i = bb->nstmts - 1; i > after; i--) {
        mark_stmt(bk, bb->stmts[i]);
        for (s = 0; s < nl; s++) {
            if (bk->def[s])
                bits[s] = 0;
            if (bk->use[s])
                bits[s] = 1;
        }
    }
    i = 0;
    while (i < bk->cur.n) {
        Loan *l = &bk->cur.items[i];
        int idx;
        if (!l->borrower || !strcmp(l->borrower, USE_BORROWER)) {
            bk->cur.items[i] = bk->cur.items[bk->cur.n - 1];
            bk->cur.n--;
            continue;
        }
        idx = loc_idx(bk, l->borrower);
        if (idx >= 0 && !bits[idx]) {
            bk->cur.items[i] = bk->cur.items[bk->cur.n - 1];
            bk->cur.n--;
            continue;
        }
        i++;
    }
    free(bits);
}

static MirPlace *ast_place(CG *cg, Expr *e) {
    if (!e)
        return NULL;
    switch (e->kind) {
    case EX_IDENT: {
        MirPlace *p = (MirPlace *)xmalloc(sizeof(MirPlace));
        char *left, *right;
        memset(p, 0, sizeof(MirPlace));
        if (split_dotted(e->as.ident.name, &left, &right) &&
            !import_try(cg, left)) {
            MirPlace *b = (MirPlace *)xmalloc(sizeof(MirPlace));
            memset(b, 0, sizeof(MirPlace));
            b->kind = MP_LOCAL;
            b->as.local = left;
            p->kind = MP_FIELD;
            p->as.field.base = b;
            p->as.field.field = right;
            return p;
        }
        p->kind = MP_LOCAL;
        p->as.local = xstrdup(e->as.ident.name);
        return p;
    }
    case EX_FIELD: {
        MirPlace *b = ast_place(cg, e->as.field.base);
        MirPlace *p;
        if (!b)
            return NULL;
        p = (MirPlace *)xmalloc(sizeof(MirPlace));
        memset(p, 0, sizeof(MirPlace));
        p->kind = MP_FIELD;
        p->as.field.base = b;
        p->as.field.field = xstrdup(e->as.field.name);
        return p;
    }
    case EX_UNARY:
        if (!strcmp(e->as.unary.op, "*")) {
            MirPlace *b = ast_place(cg, e->as.unary.operand);
            MirPlace *p;
            if (!b)
                return NULL;
            p = (MirPlace *)xmalloc(sizeof(MirPlace));
            memset(p, 0, sizeof(MirPlace));
            p->kind = MP_DEREF;
            p->as.deref = b;
            return p;
        }
        return NULL;
    case EX_INDEX: {
        MirPlace *b = ast_place(cg, e->as.index.base);
        MirPlace *p;
        if (!b)
            return NULL;
        p = (MirPlace *)xmalloc(sizeof(MirPlace));
        memset(p, 0, sizeof(MirPlace));
        p->kind = MP_INDEX;
        p->as.index.base = b;
        p->as.index.index = e->as.index.index;
        return p;
    }
    default:
        return NULL;
    }
}

static void walk_expr(BK *bk, Expr *e, const char *ret_to);

static FuncSig *call_sig_of(BK *bk, Expr *e, int *self_off, char **recv) {
    char *left, *right;
    *self_off = 0;
    *recv = NULL;
    if (split_dotted(e->as.call.name, &left, &right)) {
        const char *pkg = import_try(bk->cg, left);
        if (pkg) {
            FuncSig *sig = sig_find_in(bk->cg, pkg, right);
            return sig ? sig : generic_call_sig(bk->cg, pkg, right, e);
        }
        *recv = (char *)loc_key(bk, left);
        *self_off = 1;
        {
            const char *rt = local_ty(bk, left);
            StructDef *sd = rt ? struct_of_type(bk->cg, rt) : NULL;
            if (sd)
                return method_find(bk->cg, sd, right, e->line);
        }
        return NULL;
    }
    {
        FuncSig *sig = sig_find_in(bk->cg, bk->cg->cur_pkg, e->as.call.name);
        return sig ? sig
                   : generic_call_sig(bk->cg, bk->cg->cur_pkg,
                                      e->as.call.name, e);
    }
}

/* Can a value of this type name something borrowed: a reference, a struct
 * with one among its fields, or an opt, result, list or map of these? */
static int holds_ref(BK *bk, const char *t) {
    StructDef *sd;
    char *a = NULL, *b = NULL;
    if (!t || !strchr(t, '&')) {
        sd = t ? struct_of_type(bk->cg, t) : NULL;
        for (int i = 0; sd && i < sd->nfields; i++)
            if (wrap_is_ref(sd->ftypes[i], NULL))
                return 1;
        if (!t || sd)
            return 0;
    }
    if (wrap_is_ref(t, NULL))
        return 1;
    if (is_opt(t))
        return holds_ref(bk, opt_inner(t));
    if (is_arr(t))
        return holds_ref(bk, arr_elem(t));
    if (is_result(t)) {
        result_te(t, &a, &b);
        return holds_ref(bk, a) || holds_ref(bk, b);
    }
    if (is_map(t)) {
        map_kv(t, &a, &b);
        return holds_ref(bk, b);
    }
    sd = struct_of_type(bk->cg, t);
    for (int i = 0; sd && i < sd->nfields; i++)
        if (wrap_is_ref(sd->ftypes[i], NULL))
            return 1;
    return 0;
}

/* Is a value of this type an object, or a struct with one among its fields?
 * A function given one can return a reference into the object. */
static int holds_object(BK *bk, const char *t) {
    StructDef *sd;
    char *in = NULL;
    if (!t)
        return 0;
    if (is_object(bk, t))
        return 1;
    if (type_wrap(t, &in) != TW_NONE)
        return 0;
    sd = struct_of_type(bk->cg, t);
    for (int i = 0; sd && i < sd->nfields; i++)
        if (holds_object(bk, sd->ftypes[i]))
            return 1;
    return 0;
}

/* May the result borrow what argument pi does? Any of them, unless the
 * return type names a lifetime: then those that name it (check_ret_loans
 * holds the body to that). */
static int param_feeds_ret(BK *bk, FuncSig *sig, int pi) {
    char *ret_lt, *plt;
    if (!sig || !sig->ret_slang || pi < 0 || pi >= sig->nparams)
        return 0;
    ret_lt = type_lifetime(sig->ret_slang);
    if (!ret_lt)
        return holds_ref(bk, sig->param_slang[pi]) ||
               holds_object(bk, sig->param_slang[pi]);
    if (!holds_ref(bk, sig->param_slang[pi]))
        return 0;
    plt = type_lifetime(sig->param_slang[pi]);
    return plt && !strcmp(plt, ret_lt);
}

static int arena_alloc_meth(const char *meth) {
    return meth && (!strcmp(meth, "alloc") || !strcmp(meth, "alloc_bytes") ||
                    !strcmp(meth, "wire"));
}

static int arena_method_call(BK *bk, Expr *e, char **recv, const char **meth) {
    char *left, *right;
    const char *ty;
    *recv = NULL;
    *meth = NULL;
    if (!e || e->kind != EX_CALL ||
        !split_dotted(e->as.call.name, &left, &right))
        return 0;
    if (import_try(bk->cg, left))
        return 0;
    ty = local_ty(bk, left);
    if (!ty || !type_is_arena(ty))
        return 0;
    *recv = (char *)loc_key(bk, left);
    *meth = right;
    return 1;
}

/* The result of a call, which `bind` keeps, may be a reference into the
 * object that argument `a` is, or holds: `a` must keep it as long. `pt` is
 * the parameter's type, or NULL when the callee is not known. */
static void feed_object(BK *bk, Expr *a, const char *pt, const char *bind) {
    MirPlace *p = ast_place(bk->cg, a), *bad = NULL;
    const char *t = p ? place_ty(bk, p) : NULL;
    const char *base = place_base(bk, p);
    char *in = NULL;
    int by_ref, is_ref;
    if (!t)
        t = a->inf_ty;
    if (!t || (p && loc_idx(bk, base) < 0))
        return;
    is_ref = wrap_is_ref(t, NULL);
    by_ref = pt ? wrap_is_ref(pt, NULL) : is_ref;
    if (is_ref)
        type_wrap(t, &in);
    if (!holds_object(bk, is_ref ? in : t) || (by_ref && !is_ref && !p))
        return;
    if (!p) {
        /* a call that returned a reference was looked at on its own */
        if (!is_ref)
            refuse_tmp(is_ret(bind), a->line);
        return;
    }
    if (is_ref) {
        MirPlace d;
        memset(&d, 0, sizeof d);
        d.kind = MP_DEREF;
        d.as.deref = p;
        if (!place_owned(bk, &d, is_ret(bind), &bad) &&
            (bad || !by_ref || is_object(bk, in)))
            refuse_ref(place_text(bad ? bad : &d), is_ret(bind), a->line);
    } else if (!place_owned(bk, p, is_ret(bind), &bad)) {
        refuse_ref(place_text(bad ? bad : p), is_ret(bind), a->line);
    }
    if (local_is_ref(bk, base))
        copy_loans(bk, base, bind, 0, a->line);
    else
        add_loan(bk, p, 1, 0, bind, a->line);
}

static void walk_call(BK *bk, Expr *e, const char *ret_to) {
    int i, ret_ref, self_off = 0;
    char *recv = NULL;
    const char *ameth = NULL;
    FuncSig *sig = call_sig_of(bk, e, &self_off, &recv);
    const char *rt = sig && sig->ret_slang ? sig->ret_slang : e->inf_ty;
    char *arecv = NULL;
    if (arena_method_call(bk, e, &arecv, &ameth) && arena_alloc_meth(ameth)) {
        recv = arecv;
        MirPlace tmp;
        memset(&tmp, 0, sizeof(tmp));
        tmp.kind = MP_LOCAL;
        tmp.as.local = recv;
        access_place(bk, &tmp, 0, 0, e->line);
        if (ret_to) {
            if (local_is_ref(bk, recv) || has_loans(bk, recv))
                copy_loans(bk, recv, ret_to, 1, e->line);
            else
                ls_add(&bk->cur, recv, "", ret_to, 1, e->line);
        }
        for (i = 0; i < e->as.call.nargs; i++)
            walk_expr(bk, e->as.call.args[i], NULL);
        return;
    }
    if (recv) {
        MirPlace tmp;
        memset(&tmp, 0, sizeof(tmp));
        tmp.kind = MP_LOCAL;
        tmp.as.local = recv;
        int rmut = 0;
        if (sig && sig->nparams > 0 && wrap_is_ref(sig->param_slang[0], &rmut))
            borrow_place(bk, &tmp, rmut, NULL, e->line);
        else
            access_place(bk, &tmp, 0, 0, e->line);
        if (holds_ref(bk, rt) && param_feeds_ret(bk, sig, 0)) {
            const char *bind = ret_to ? ret_to : USE_BORROWER;
            const char *pt = sig->param_slang[0];
            if (local_is_ref(bk, recv) || holds_object(bk, pt)) {
                Expr self;
                memset(&self, 0, sizeof(self));
                self.kind = EX_IDENT;
                self.line = e->line;
                self.as.ident.name = (char *)shown(recv);
                feed_object(bk, &self, pt, bind);
            }
            if (local_is_ref(bk, recv) || has_loans(bk, recv))
                copy_loans(bk, recv, bind, 0, e->line);
            else if (!holds_object(bk, pt))
                ls_add(&bk->cur, recv, "", bind, 0, e->line);
        }
    }
    ret_ref = holds_ref(bk, rt);
    /* push(xs, &v): the list borrows v from here on */
    if (!sig && e->as.call.nargs == 2 && !strcmp(e->as.call.name, "push")) {
        MirPlace *to = ast_place(bk->cg, e->as.call.args[0]);
        const char *base = place_base(bk, to);
        if (base && loc_idx(bk, base) >= 0 && holds_ref(bk, place_ty(bk, to))) {
            walk_expr(bk, e->as.call.args[0], NULL);
            walk_expr(bk, e->as.call.args[1], base);
            return;
        }
    }
    /* the callee of a call through a function value is an expression like
     * any other: what it borrows and moves counts */
    if (e->as.call.callee)
        walk_expr(bk, e->as.call.callee, NULL);
    for (i = 0; i < e->as.call.nargs; i++) {
        Expr *a = e->as.call.args[i];
        const char *bind = NULL;
        if (ret_ref && (!sig || param_feeds_ret(bk, sig, i + self_off)))
            bind = ret_to ? ret_to : USE_BORROWER;
        walk_expr(bk, a, bind);
        if (bind)
            feed_object(bk, a, sig ? sig->param_slang[i + self_off] : NULL,
                        bind);
    }
}

/* The value a path of fields, elements and `*` starts from, when that is not
 * a variable: the call in f(x).a.b. */
static Expr *path_start(Expr *e) {
    for (;;) {
        if (e->kind == EX_FIELD)
            e = e->as.field.base;
        else if (e->kind == EX_INDEX)
            e = e->as.index.base;
        else if (e->kind == EX_UNARY && !strcmp(e->as.unary.op, "*"))
            e = e->as.unary.operand;
        else
            return e;
    }
}

static void walk_expr(BK *bk, Expr *e, const char *ret_to) {
    int i;
    if (!e)
        return;
    switch (e->kind) {
    case EX_IDENT: {
        MirPlace *p = ast_place(bk->cg, e);
        int moving = 0;
        const char *ty;
        if (!p)
            return;
        ty = place_ty(bk, p);
        if (!ty && place_deep(p))
            ty = e->inf_ty;
        if (ty && !type_is_copy(bk->cg, ty) && !local_is_ref(bk, place_base(bk, p)))
            moving = 1;
        if (!place_deep(p) &&
            (local_is_ref(bk, place_base(bk, p)) || has_loans(bk, place_base(bk, p)))) {
            if (ret_to)
                copy_loans(bk, place_base(bk, p), ret_to, 0, e->line);
            if (ty && !type_is_copy(bk->cg, ty))
                ls_kill_borrower(&bk->cur, place_base(bk, p));
        } else {
            access_place(bk, p, 0, moving, e->line);
        }
        return;
    }
    case EX_FIELD:
    case EX_INDEX: {
        MirPlace *p = ast_place(bk->cg, e);
        if (!p)
            walk_expr(bk, path_start(e), holds_ref(bk, e->inf_ty) ? ret_to
                                                                  : NULL);
        if (ret_to && p && has_loans(bk, place_base(bk, p)))
            copy_loans(bk, place_base(bk, p), ret_to, 0, e->line);
        access_place(bk, p, 0, 0, e->line);
        if (e->kind == EX_INDEX)
            walk_expr(bk, e->as.index.index, NULL);
        return;
    }
    case EX_UNARY:
        if (!strcmp(e->as.unary.op, "&") || !strcmp(e->as.unary.op, "&mut")) {
            MirPlace *p = ast_place(bk->cg, e->as.unary.operand);
            int mut = !strcmp(e->as.unary.op, "&mut");
            if (p) {
                borrow_place(bk, p, mut, ret_to, e->line);
            } else {
                Expr *from = path_start(e->as.unary.operand);
                if (ret_to && from->inf_ty && !holds_ref(bk, from->inf_ty) &&
                    from != e->as.unary.operand)
                    refuse_tmp(is_ret(ret_to), e->line);
                walk_expr(bk, from, ret_to);
            }
            return;
        }
        if (!strcmp(e->as.unary.op, "*")) {
            MirPlace *p = ast_place(bk->cg, e);
            if (!p)
                walk_expr(bk, path_start(e), NULL);
            access_place(bk, p, 0, 0, e->line);
            return;
        }
        walk_expr(bk, e->as.unary.operand, NULL);
        return;
    case EX_BINARY:
        walk_expr(bk, e->as.binary.lhs, NULL);
        walk_expr(bk, e->as.binary.rhs, NULL);
        return;
    case EX_SPAWN:
        walk_expr(bk, e->as.spawn.call, NULL);
        return;
    case EX_SWITCH:
        /* Nested inside another expression (MIR decomposes a
         * top-level switch into blocks itself): walk every child so
         * borrows in the scrutinee, labels, or arm values are seen. */
        walk_expr(bk, e->as.switch_expr.scrut, NULL);
        for (i = 0; i < e->as.switch_expr.ncases; i++) {
            int j;
            for (j = 0; j < e->as.switch_expr.cases[i].nvals; j++)
                walk_expr(bk, e->as.switch_expr.cases[i].vals[j], NULL);
            walk_expr(bk, e->as.switch_expr.cases[i].value, NULL);
        }
        if (e->as.switch_expr.def)
            walk_expr(bk, e->as.switch_expr.def, NULL);
        return;
    case EX_CALL:
        walk_call(bk, e, ret_to);
        return;
    case EX_METHOD: {
        /* walk_call tracks which named local a method borrows from. A
         * receiver that is an arbitrary expression has no name to record a
         * loan against, so a result that borrows from `self` cannot be
         * tracked -- and a reference into a temporary would dangle anyway.
         * Refuse it with a way out, instead of accepting it unchecked. */
        if (holds_ref(bk, e->inf_ty))
            cg_error(e->line,
                     "method '%s' returns a reference, so it cannot be "
                     "called on a temporary or a field/element path: bind "
                     "the receiver to a variable first, so the borrow has "
                     "an owner",
                     e->as.method.name);
        MirPlace *p = ast_place(bk->cg, e->as.method.recv);
        const char *rt = p ? place_ty(bk, p)
                           : (e->as.method.recv->inf_ty
                                  ? e->as.method.recv->inf_ty
                                  : infer_type(bk->cg, e->as.method.recv));
        FuncSig *sig = NULL;
        if (rt && !type_is_arena(rt) && !type_is_link(rt) &&
            !type_is_trip(rt)) {
            StructDef *sd = struct_of_type(bk->cg, rt);
            int fld = -1;
            for (int fi = 0; sd && fi < sd->nfields; fi++) {
                if (!strcmp(sd->fields[fi], e->as.method.name) &&
                    is_fn(sd->ftypes[fi])) {
                    fld = fi;
                    break;
                }
            }
            if (sd && fld < 0)
                sig = method_find(bk->cg, sd, e->as.method.name, e->line);
        }
        int rmut = 0;
        if (p && expr_lvalue_for_borrow(e->as.method.recv) && sig &&
            sig->nparams > 0 && wrap_is_ref(sig->param_slang[0], &rmut)) {
            borrow_place(bk, p, rmut, NULL, e->line);
        } else {
            walk_expr(bk, e->as.method.recv, NULL);
        }
        for (i = 0; i < e->as.method.nargs; i++)
            walk_expr(bk, e->as.method.args[i], NULL);
        return;
    }
    case EX_CAST:
        walk_expr(bk, e->as.cast.operand, ret_to);
        return;
    case EX_SLICE:
        walk_expr(bk, e->as.slice.base, NULL);
        walk_expr(bk, e->as.slice.start, NULL);
        walk_expr(bk, e->as.slice.end, NULL);
        return;
    case EX_LIST:
        for (i = 0; i < e->as.list.nelems; i++)
            walk_expr(bk, e->as.list.elems[i],
                      holds_ref(bk, e->inf_ty) ? ret_to : NULL);
        return;
    case EX_MAPLIT:
        for (i = 0; i < e->as.maplit.npairs; i++) {
            walk_expr(bk, e->as.maplit.keys[i], NULL);
            walk_expr(bk, e->as.maplit.vals[i],
                      holds_ref(bk, e->inf_ty) ? ret_to : NULL);
        }
        return;
    case EX_STRUCTLIT: {
        StructDef *sd =
            struct_find_canon(bk->cg, structlit_type(bk->cg, e));
        for (i = 0; i < e->as.structlit.nfields; i++) {
            const char *bind = NULL;
            if (sd) {
                int f;
                for (f = 0; f < sd->nfields; f++) {
                    int mut = 0;
                    if (strcmp(sd->fields[f], e->as.structlit.fields[i]))
                        continue;
                    if (wrap_is_ref(sd->ftypes[f], &mut))
                        bind = ret_to ? ret_to : USE_BORROWER;
                    break;
                }
            }
            walk_expr(bk, e->as.structlit.vals[i], bind);
        }
        return;
    }
    default:
        return;
    }
}

static void walk_rvalue(BK *bk, MirRvalue *r, const char *dest) {
    if (!r)
        return;
    switch (r->kind) {
    case MR_USE: {
        const char *base = place_base(bk, r->place);
        int moving = 0;
        const char *ty = place_ty(bk, r->place);
        if (base && local_is_ref(bk, base) && !place_deep(r->place)) {
            int mut = 0;
            wrap_is_ref(ty, &mut);
            copy_loans(bk, base, dest, mut, r->line);
            if (mut)
                ls_kill_borrower(&bk->cur, base);
            return;
        }
        /* a struct holding references, or one read out of it, borrows what
           the struct does */
        if (dest && base && holds_ref(bk, ty) &&
            has_loans(bk, base))
            copy_loans(bk, base, dest, 0, r->line);
        if (ty && !type_is_copy(bk->cg, ty))
            moving = 1;
        access_place(bk, r->place, 0, moving, r->line);
        return;
    }
    case MR_REF:
        borrow_place(bk, r->place, 0, dest, r->line);
        return;
    case MR_REFMUT:
        borrow_place(bk, r->place, 1, dest, r->line);
        return;
    case MR_EXPR:
        walk_expr(bk, r->expr, dest);
        return;
    }
}

/* Is the storage at root.path inside root itself, not behind a reference, a
 * gc struct or a list that root only points to? */
static int in_own_storage(BK *bk, const char *root, const char *path) {
    const char *t = local_ty(bk, root);
    path = path_of(path);
    while (t && *path) {
        const char *end = strchr(path, '.');
        size_t n = end ? (size_t)(end - path) : strlen(path);
        StructDef *sd;
        int f;
        if (wrap_is_ref(t, NULL) || struct_type_is_gc(bk->cg, t))
            return 0;
        sd = struct_of_type(bk->cg, t);
        for (f = 0; sd && f < sd->nfields; f++)
            if (strlen(sd->fields[f]) == n && !strncmp(sd->fields[f], path, n))
                break;
        if (!sd || f == sd->nfields)
            return 0;
        t = sd->ftypes[f];
        path = end ? end + 1 : path + n;
    }
    return t && !wrap_is_ref(t, NULL);
}

/* The function has stored over by-value parameter `name`, so what it holds
 * now is this function's to release. */
static void check_ret_replaced(BK *bk, const char *name, int line) {
    int i = loc_idx(bk, name);
    if (i >= 0 && bk->is_param[i] && bk->replaced[i] &&
        !local_is_ref(bk, name))
        cg_error(line,
                 "cannot return a reference into parameter '%s': the function "
                 "may store a new value in it, which is gone when the "
                 "function returns",
                 shown(name));
}

static void no_ret_param(const char *name, int line) {
    cg_error(line,
             "cannot return borrow of parameter '%s': it is passed by value, "
             "so it is gone when the function returns; take it as a reference",
             shown(name));
}

/* What is returned borrows `origin`. A return type that names a lifetime
 * tells callers to look only at the arguments that name it too, so anything
 * else must not be returned, a parameter without a lifetime included. */
static void check_ret_lt(BK *bk, const char *origin, int line) {
    char *want, *got;
    if (!origin)
        return;
    want = type_lifetime(bk->cg->cur_ret);
    if (!want)
        return;
    got = type_lifetime(local_ty(bk, origin));
    if (got && strcmp(want, got))
        cg_error(line,
                 "lifetime mismatch: cannot return '%s' with lifetime '%s' "
                 "where '%s' expected",
                 origin, got, want);
    if (got || !name_is_param(bk, origin) ||
        (!holds_ref(bk, local_ty(bk, origin)) &&
         !holds_object(bk, local_ty(bk, origin))))
        return;
    origin = shown(origin);
    if (local_is_ref(bk, origin))
        cg_error(line,
                 "lifetime mismatch: cannot return '%s', which has no "
                 "lifetime, where '%s' expected: give its type the lifetime "
                 "'%s' too",
                 origin, want, want);
    cg_error(line,
             "lifetime mismatch: cannot return a reference held by '%s' "
             "where '%s' expected: remove the lifetime from the return type",
             origin, want);
}

/* Everything `borrower` may refer to must outlive the function. */
static void check_ret_loans(BK *bk, const char *borrower, int line) {
    for (int i = 0; i < bk->cur.n; i++) {
        Loan *l = &bk->cur.items[i];
        if (!l->borrower || strcmp(l->borrower, borrower))
            continue;
        if (!name_is_param(bk, l->root)) {
            if (!local_is_ref(bk, l->root))
                cg_error(line, "cannot return borrow of local '%s'",
                         shown(l->root));
        } else if (holds_ref(bk, bk->cg->cur_ret) &&
                   /* a parameter holding references is seeded with a loan of
                      itself, which stands for what they refer to */
                   !(!*path_of(l->path) &&
                     holds_ref(bk, local_ty(bk, l->root))) &&
                   in_own_storage(bk, l->root, l->path)) {
            no_ret_param(l->root, line);
        } else {
            check_ret_replaced(bk, l->root, line);
        }
        check_ret_lt(bk, l->root, line);
    }
}

static void check_return(BK *bk, MirRvalue *r, int line) {
    const char *base;
    if (!r)
        return;
    if (r->kind == MR_REF || r->kind == MR_REFMUT) {
        base = place_base(bk, r->place);
        if (!base)
            return;
        check_kept(bk, r->place, RET_BORROWER, line);
        if (local_is_ref(bk, base)) {
            if (has_loans(bk, base))
                check_ret_loans(bk, base, line);
            else
                check_ret_lt(bk, base, line);
            return;
        }
        if (!name_is_param(bk, base))
            cg_error(line, "cannot return borrow of local '%s'", shown(base));
        if (in_own_storage(bk, base, fields_of(r->place)))
            no_ret_param(base, line);
        check_ret_replaced(bk, base, line);
        check_ret_lt(bk, base, line);
        return;
    }
    if (r->kind == MR_USE) {
        base = place_base(bk, r->place);
        if (!base)
            return;
        if (r->place && r->place->kind == MP_DEREF)
            return;
        if (has_loans(bk, base))
            check_ret_loans(bk, base, line);
        else if (local_is_ref(bk, base) && !place_deep(r->place))
            check_ret_lt(bk, base, line);
        return;
    }
    if (r->kind == MR_EXPR && r->expr) {
        char *arecv = NULL;
        const char *ameth = NULL;
        if (arena_method_call(bk, r->expr, &arecv, &ameth) &&
            arena_alloc_meth(ameth)) {
            if (has_loans(bk, arecv))
                check_ret_loans(bk, arecv, line);
            else if (local_is_ref(bk, arecv))
                check_ret_lt(bk, arecv, line);
            else if (!name_is_param(bk, arecv))
                cg_error(line, "cannot return borrow of local '%s'",
                         shown(arecv));
            return;
        }
        if (holds_ref(bk, r->expr->inf_ty) || holds_ref(bk, bk->cg->cur_ret)) {
            walk_rvalue(bk, r, RET_BORROWER);
            check_ret_loans(bk, RET_BORROWER, line);
            ls_kill_borrower(&bk->cur, RET_BORROWER);
            if (r->expr->kind == EX_UNARY &&
                (!strcmp(r->expr->as.unary.op, "&") ||
                 !strcmp(r->expr->as.unary.op, "&mut"))) {
                MirPlace *p = ast_place(bk->cg, r->expr->as.unary.operand);
                base = place_base(bk, p);
                if (base && !local_is_ref(bk, base) && !name_is_param(bk, base))
                    cg_error(line, "cannot return borrow of local '%s'", shown(base));
            }
        }
    }
}

/* Whatever a reference in use here borrows must still be there. */
static void check_scopes(BK *bk, int line) {
    for (int i = 0; i < bk->cur.n; i++) {
        Loan *l = &bk->cur.items[i];
        int root = loc_idx(bk, l->root);
        if (!l->borrower || root < 0 || bk->is_param[root] ||
            scope_within(bk, bk->cur_scope, bk->fn->locals[root].scope))
            continue;
        cg_error(line ? line : l->line,
                 "'%s' does not live long enough: it is gone after the block "
                 "it is declared in, and '%s' still borrows it",
                 shown(l->root), shown(l->borrower));
    }
}

static void walk_stmt(BK *bk, MirStmt *s) {
    const char *dest = NULL;
    int keeps = 0;
    bk->cur_scope = s->scope;
    check_scopes(bk, s->line);
    if (s->dest && s->dest->kind == MP_LOCAL)
        dest = loc_key(bk, s->dest->as.local);
    if (s->dest) {
        const char *base = place_base(bk, s->dest);
        keeps = holds_ref(bk, place_ty(bk, s->dest));
        if (!dest || !local_is_ref(bk, dest))
            access_place(bk, s->dest, 1, 0, s->line);
        /* v.r = &x: v borrows x too, besides what it did */
        if (!dest && keeps && base && loc_idx(bk, base) >= 0)
            dest = base;
    }
    if (dest && keeps) {
        /* the old value's loans go only once the new one is worked out: it
           may be made from it (r = f(r)) */
        int whole = !place_deep(s->dest), n;
        walk_rvalue(bk, s->src,
                    strncmp(dest, "_def_", 5) ? NEW_BORROWER : dest);
        if (whole && strncmp(dest, "_def_", 5))
            ls_kill_borrower(&bk->cur, dest);
        n = bk->cur.n;
        for (int i = 0; i < n; i++) {
            Loan l = bk->cur.items[i];
            if (l.borrower && !strcmp(l.borrower, NEW_BORROWER))
                ls_add(&bk->cur, l.root, l.path, dest, l.mut, l.line);
        }
        ls_kill_borrower(&bk->cur, NEW_BORROWER);
    } else {
        walk_rvalue(bk, s->src, dest);
    }
    if (dest && !strncmp(dest, "_def_", 5)) {
        int i;
        for (i = 0; i < bk->cur.n; i++) {
            Loan *l = &bk->cur.items[i];
            if (!l->borrower || strcmp(l->borrower, dest))
                continue;
            int ri = loc_idx(bk, l->root);
            if (ri >= 0 && bk->fn->locals[ri].inner_scope && !bk->is_param[ri])
                cg_error(s->line,
                         "deferred call cannot borrow inner-scope variable '%s': "
                         "declare '%s' at function scope or pass it by value",
                         shown(l->root), shown(l->root));
        }
    }
}

/* The loop variable takes the next element: the last one goes, and a new
 * one that holds references borrows what the list does. */
static void bind_loop_var(BK *bk, MirTerm *t, const char *name) {
    const char *key, *base;
    if (!name)
        return;
    key = loc_key(bk, name);
    for (int i = 0; i < bk->cur.n; i++) {
        Loan *l = &bk->cur.items[i];
        if (l->borrower && !strcmp(l->root, key) && strcmp(l->borrower, key))
            cg_error(l->line,
                     "'%s' does not live long enough: the loop's next round "
                     "gives it a new value, and '%s' still borrows it",
                     shown(key), shown(l->borrower));
    }
    if (!holds_ref(bk, local_ty(bk, key)) || !t->iter)
        return;
    ls_kill_borrower(&bk->cur, key);
    base = t->iter->kind == MR_USE ? place_base(bk, t->iter->place) : NULL;
    if (base && has_loans(bk, base))
        copy_loans(bk, base, key, 0, t->line);
}

static void walk_term(BK *bk, MirTerm *t) {
    bk->cur_scope = t->scope;
    check_scopes(bk, t->line);
    if (t->cond)
        access_place(bk, t->cond, 0, 0, t->line);
    if (t->kind == MT_RETURN)
        check_return(bk, t->ret, t->line);
    else
        walk_rvalue(bk, t->ret, NULL);
    walk_rvalue(bk, t->iter, NULL);
    if (t->kind == MT_FOR_IN) {
        bind_loop_var(bk, t, t->name);
        bind_loop_var(bk, t, t->name2);
    }
}

static void seed_params(BK *bk) {
    int i;
    for (i = 0; i < bk->fn->nlocals; i++) {
        int mut = 0;
        if (!bk->is_param[i])
            continue;
        if (wrap_is_ref(bk->fn->locals[i].ty, &mut)) {
            ls_add(&bk->cur, bk->fn->locals[i].name, "",
                   bk->fn->locals[i].name, mut, 0);
            continue;
        }
        {
            StructDef *sd = struct_of_type(bk->cg, bk->fn->locals[i].ty);
            int f, hold = 0;
            if (!sd)
                continue;
            for (f = 0; f < sd->nfields; f++) {
                int fm = 0;
                if (wrap_is_ref(sd->ftypes[f], &fm)) {
                    hold = 1;
                    mut = mut || fm;
                }
            }
            if (hold)
                ls_add(&bk->cur, bk->fn->locals[i].name, "",
                       bk->fn->locals[i].name, mut, 0);
        }
    }
}

static void run_block(BK *bk, int bbi, LoanSet *out) {
    MirBlock *bb = &bk->fn->blocks[bbi];
    int i;
    kill_dead(bk, bbi, -1);
    for (i = 0; i < bb->nstmts; i++) {
        walk_stmt(bk, bb->stmts[i]);
        kill_dead(bk, bbi, i);
    }
    walk_term(bk, &bb->term);
    ls_kill_temps(&bk->cur);
    ls_clone_into(out, &bk->cur);
}

/* fn->sig is set directly at MIR lowering time (compute_mir), from the
 * exact FuncSig that body was lowered from. It used to be re-derived here
 * by splitting fn->name on its first dot -- which cannot tell a package
 * name from a struct name, and cannot parse a generic instance's
 * three-part display name ("pkg.Box[int].get") at all, silently returning
 * NULL for every one. */
static FuncSig *mir_sig(CG *cg, MirFn *fn) {
    (void)cg;
    return (FuncSig *)fn->sig;
}

static void check_fn(CG *cg, MirFn *fn) {
    BK bk;
    FuncSig *sig;
    LoanSet *outs;
    int nbb = fn->nblocks;
    int *predn, **preds;
    int b, i, s, ns, changed, succs[8];
    memset(&bk, 0, sizeof(bk));
    bk.cg = cg;
    bk.fn = fn;
    bk.nlocs = fn->nlocals;
    int cap = 32;
    while (cap < fn->nlocals * 2)
        cap *= 2;
    bk.loc_ht_mask = cap - 1;
    bk.loc_ht = (int *)xmalloc((size_t)cap * sizeof(int));
    memset(bk.loc_ht, 0xff, (size_t)cap * sizeof(int));
    bk.same = (int *)xmalloc((size_t)(bk.nlocs ? bk.nlocs : 1) * sizeof(int));
    for (i = 0; i < fn->nlocals; i++) {
        int slot = (int)(bk_hash(fn->locals[i].name) &
                         (unsigned long long)bk.loc_ht_mask);
        while (bk.loc_ht[slot] >= 0 &&
               strcmp(fn->locals[bk.loc_ht[slot]].name, fn->locals[i].name))
            slot = (slot + 1) & bk.loc_ht_mask;
        bk.same[i] = bk.loc_ht[slot];
        bk.loc_ht[slot] = i;
    }
    bk.use = (int *)xmalloc((size_t)(bk.nlocs ? bk.nlocs : 1) * sizeof(int));
    bk.def = (int *)xmalloc((size_t)(bk.nlocs ? bk.nlocs : 1) * sizeof(int));
    bk.is_param = (int *)xmalloc((size_t)(bk.nlocs ? bk.nlocs : 1) * sizeof(int));
    memset(bk.is_param, 0, (size_t)(bk.nlocs ? bk.nlocs : 1) * sizeof(int));
    bk.replaced = (int *)xmalloc((size_t)(bk.nlocs ? bk.nlocs : 1) * sizeof(int));
    memset(bk.replaced, 0, (size_t)(bk.nlocs ? bk.nlocs : 1) * sizeof(int));
    sig = mir_sig(cg, fn);
    cg->cur_ret = sig ? sig->ret_slang : NULL;
    if (sig) {
        int n = sig->nparams;
        if (n > fn->nlocals)
            n = fn->nlocals;
        for (i = 0; i < n; i++)
            bk.is_param[i] = 1;
    }
    var_scope_reset(cg);
    var_scope_push(cg);
    cg->cur_pkg = fn->pkg;
    cg->tenv = (TypeEnv *)fn->tenv;
    for (i = 0; i < fn->nlocals; i++)
        if (fn->locals[i].ty)
            var_push(cg, fn->locals[i].name, fn->locals[i].ty);
    compute_liveness(&bk);
    outs = (LoanSet *)xmalloc((size_t)nbb * sizeof(LoanSet));
    memset(outs, 0, (size_t)nbb * sizeof(LoanSet));
    predn = (int *)xmalloc((size_t)nbb * sizeof(int));
    preds = (int **)xmalloc((size_t)nbb * sizeof(int *));
    memset(predn, 0, (size_t)nbb * sizeof(int));
    for (b = 0; b < nbb; b++)
        preds[b] = (int *)xmalloc((size_t)nbb * sizeof(int));
    for (b = 0; b < nbb; b++) {
        ns = term_succs(&fn->blocks[b].term, succs, 8);
        for (s = 0; s < ns; s++)
            preds[succs[s]][predn[succs[s]]++] = b;
    }
    changed = 1;
    while (changed) {
        changed = 0;
        bk.more = 0;
        for (b = 0; b < nbb; b++) {
            LoanSet next;
            memset(&next, 0, sizeof(next));
            memset(&bk.cur, 0, sizeof(bk.cur));
            if (b == 0)
                seed_params(&bk);
            for (i = 0; i < predn[b]; i++)
                ls_union(&bk.cur, &outs[preds[b][i]]);
            run_block(&bk, b, &next);
            if (!ls_eq(&outs[b], &next)) {
                ls_clone_into(&outs[b], &next);
                changed = 1;
            }
        }
        changed |= bk.more;
    }
    free(bk.loc_ht);
    free(bk.same);
    free(bk.replaced);
}

void compute_borrowck(CG *cg, Package *pkgs, int npkgs, int main_index) {
    int i;
    (void)pkgs;
    (void)npkgs;
    (void)main_index;
    for (i = 0; i < cg->mirs.count; i++)
        check_fn(cg, cg->mirs.items[i]);
    cg->tenv = NULL;
}
