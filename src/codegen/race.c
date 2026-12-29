/* Warnings for values that two tasks may use at once (--warn-races).
 * data-race-warnings-design.md has the reasons; the two rules are:
 *
 *   1. A field of a gc struct that is written somewhere with the struct's
 *      mutex held is used elsewhere without it.
 *   2. A list, map or gc struct is given to a task that changes it with no
 *      mutex held, while another task, or the spawner, uses it too.
 *
 * It works on the borrow checker's control-flow form (mir.c), so a deferred
 * unlock counts where it runs. It only reads the program. Where it cannot
 * tell, it says nothing.
 *
 * Everything is named by a path: a local, then fields ("s.lock"). A local
 * that only ever holds another place is replaced by that place. */
#include "internal.h"
#include "../diag.h"
#include "../rtpath.h"

#include <limits.h>
#include <stdarg.h>
#include <string.h>

/* Held while the caller holds a mutex that has no name here. */
#define SOME_LOCK "*"

typedef struct {
    char **v;
    int n;
} Set;

/* What is known at one point. `top`: not reached yet. */
typedef struct {
    int top;
    Set held;   /* mutexes held on every way here */
    Set fresh;  /* locals whose object no other task has yet */
    int waited; /* some way here has waited for another task */
} State;

/* An unlocked use of what a parameter leads to. */
typedef struct {
    int param;
    const char *rel; /* the fields from the parameter to it, "" for itself */
    int write;
    int waited;
    const char *file;
    int line;
} Touch;

typedef enum { EV_WAIT, EV_DEF, EV_TOUCH, EV_CALL, EV_SPAWN } EvKind;

typedef struct RFn RFn;

typedef struct {
    EvKind kind;
    char *path;   /* DEF, TOUCH */
    int write;    /* TOUCH */
    RFn *callee;  /* CALL, SPAWN */
    char **args;  /* the path given for each parameter, or NULL */
    const char **names; /* ... and what the source calls it */
    int nargs;
    int locked;
    int waited;
    int line;
    const char *file;
} Ev;

typedef struct {
    Ev *v;
    int n, cap;
} Evs;

struct RFn {
    MirFn *fn;
    FuncSig *sig;
    int root;      /* also entered with nothing held: spawned, a value, main */
    int called;    /* some call to it was seen */
    int live;      /* may be entered: only these are looked at. A private
                      function with no caller is called from a generic one
                      that this program has no instance of */
    State entry;   /* what every caller has, in terms of the parameters */
    State next;    /* the same, being gathered in this round */
    Set released;  /* mutexes reached from a parameter that it gives up */
    Set acquired;  /* ... and that it returns with */
    unsigned long long publishes; /* parameters it hands to another task */
    int waits;
    int returns_fresh;
    int spawns;
    char **alias;  /* per local: the path it stands for, or NULL */
    char **key;    /* per local: its name in paths */
    int *same;     /* per local: the one before it of the same name, or -1 */
    int *ht;       /* the last local of each name, by hash */
    int htmask;
    int selects;   /* has a select */
    State *in;     /* per block */
    unsigned char *dirty; /* per block: `in` changed since it was walked */
    Evs *evs;      /* per block */
    Touch *touch;
    int ntouch, touchcap;
};

/* A use of a field that has a mutex beside it. */
typedef struct {
    const char *key; /* "pkg.Store.items" */
    const char *field;
    const char *lock;
    int write, held;
    int scalar;
    RFn *fn;
    const char *file;
    int line;
} Access;

typedef struct {
    CG *cg;
    RFn *fns;
    int n;
    RFn **ht;
    int htmask;
    RFn *f;      /* being walked */
    int scope;
    State cur;
    int block;
    int record;
    const char *file;
    char *try_tmp;  /* a local holding mutex_trylock's answer, */
    char *try_lock; /* the mutex, */
    int try_not;    /* and whether it was negated */
    Access *acc;
    int nacc, acccap;
} RC;

/* ---- Sets and states ------------------------------------------------------- */

/* A place with no path (NULL) is in no set. */
static int set_has(const Set *s, const char *p) {
    for (int i = 0; p && i < s->n; i++)
        if (!strcmp(s->v[i], p))
            return 1;
    return 0;
}

static void set_add(Set *s, const char *p) {
    if (set_has(s, p))
        return;
    s->v = (char **)xrealloc(s->v, (size_t)(s->n + 1) * sizeof(char *));
    s->v[s->n++] = xstrdup(p);
}

static void set_del(Set *s, const char *p) {
    for (int i = 0; i < s->n; i++)
        if (!strcmp(s->v[i], p)) {
            s->v[i] = s->v[--s->n];
            return;
        }
}

static Set set_copy(const Set *s) {
    Set r = {0};
    for (int i = 0; i < s->n; i++)
        set_add(&r, s->v[i]);
    return r;
}

static int set_eq(const Set *a, const Set *b) {
    if (a->n != b->n)
        return 0;
    for (int i = 0; i < a->n; i++)
        if (!set_has(b, a->v[i]))
            return 0;
    return 1;
}

static int set_meet(Set *a, const Set *b) {
    int n = a->n;
    for (int i = 0; i < a->n;)
        if (set_has(b, a->v[i]))
            i++;
        else
            a->v[i] = a->v[--a->n];
    return a->n != n;
}

/* Is `p` the place `at`, or part of it? Gives what follows. */
static const char *path_under(const char *p, const char *at) {
    size_t n = strlen(at);
    if (strncmp(p, at, n) || (p[n] && p[n] != '.' && p[n] != '['))
        return NULL;
    return p + n;
}

static void set_drop_under(Set *s, const char *at) {
    for (int i = 0; i < s->n;)
        if (path_under(s->v[i], at))
            s->v[i] = s->v[--s->n];
        else
            i++;
}

static State state_copy(const State *s) {
    State r = *s;
    r.held = set_copy(&s->held);
    r.fresh = set_copy(&s->fresh);
    return r;
}

/* Returns 1 if this changed `a`. */
static int state_meet(State *a, const State *b) {
    if (b->top)
        return 0;
    if (a->top) {
        *a = state_copy(b);
        return 1;
    }
    int changed = set_meet(&a->held, &b->held);
    changed |= set_meet(&a->fresh, &b->fresh);
    changed |= b->waited && !a->waited;
    a->waited |= b->waited;
    return changed;
}

static int state_eq(const State *a, const State *b) {
    return a->top == b->top && a->waited == b->waited &&
           set_eq(&a->held, &b->held) && set_eq(&a->fresh, &b->fresh);
}

/* ---- Locals, places, types -------------------------------------------------- */

static int in_scope(MirFn *fn, int scope, int outer) {
    while (scope != outer && scope)
        scope = fn->scopes[scope];
    return scope == outer;
}

static size_t name_hash(const char *s) {
    size_t h = 1469598103934665603ULL;
    for (; *s; s++)
        h = (h ^ (unsigned char)*s) * 1099511628211ULL;
    return h ^ h >> 29;
}

/* The slot of `name`: the last local called that, or -1. */
static int *local_slot(RFn *f, const char *name) {
    for (size_t h = name_hash(name);; h++) {
        int *at = &f->ht[h & (size_t)f->htmask];
        if (*at < 0 || !strcmp(f->fn->locals[*at].name, name))
            return at;
    }
}

/* A local's name in paths has its index too, if an earlier one has the
 * same name. */
static void index_locals(RFn *f) {
    MirFn *fn = f->fn;
    size_t n = (size_t)(fn->nlocals ? fn->nlocals : 1);
    int cap = 8;
    while (cap < fn->nlocals * 2)
        cap *= 2;
    f->htmask = cap - 1;
    f->ht = (int *)xmalloc((size_t)cap * sizeof(int));
    memset(f->ht, 0xff, (size_t)cap * sizeof(int));
    f->same = (int *)xmalloc(n * sizeof(int));
    f->key = (char **)xmalloc(n * sizeof(char *));
    for (int i = 0; i < fn->nlocals; i++) {
        int *at = local_slot(f, fn->locals[i].name);
        f->same[i] = *at;
        f->key[i] = *at < 0 ? fn->locals[i].name
                            : xasprintf("%s\x01%d", fn->locals[i].name, i);
        *at = i;
    }
}

static int local_find(RC *rc, const char *name) {
    MirFn *fn = rc->f->fn;
    int last = *local_slot(rc->f, name);
    for (int i = last; i >= 0; i = rc->f->same[i])
        if (in_scope(fn, rc->scope, fn->locals[i].scope))
            return i;
    return last;
}

static const char *unwrapped(const char *t) {
    char *inner = NULL;
    while (t && type_wrap(t, &inner) != TW_NONE)
        t = inner;
    return t;
}

static const char *field_ty(CG *cg, const char *base, const char *field) {
    StructDef *sd = base ? struct_of_type(cg, base) : NULL;
    for (int i = 0; sd && i < sd->nfields; i++)
        if (!strcmp(sd->fields[i], field))
            return sd->ftypes[i];
    return NULL;
}

static const char *place_ty(RC *rc, MirPlace *p) {
    const char *t;
    char *k = NULL, *v = NULL;
    switch (p->kind) {
    case MP_LOCAL: {
        int i = local_find(rc, p->as.local);
        return i < 0 ? NULL : rc->f->fn->locals[i].ty;
    }
    case MP_FIELD:
        return field_ty(rc->cg, unwrapped(place_ty(rc, p->as.field.base)),
                        p->as.field.field);
    case MP_DEREF:
        return unwrapped(place_ty(rc, p->as.deref));
    case MP_INDEX:
        t = unwrapped(place_ty(rc, p->as.index.base));
        if (!t)
            return NULL;
        if (is_arr(t))
            return arr_elem(t);
        if (is_map(t)) {
            map_kv(t, &k, &v);
            return v;
        }
        return NULL;
    }
    return NULL;
}

/* The path of a place, or NULL if it goes through something that has none. */
static char *path_of(RC *rc, MirPlace *p) {
    char *b;
    if (!p)
        return NULL;
    switch (p->kind) {
    case MP_LOCAL: {
        int i = local_find(rc, p->as.local);
        if (i < 0)
            return NULL;
        return rc->f->alias[i] ? rc->f->alias[i] : rc->f->key[i];
    }
    case MP_FIELD:
        b = path_of(rc, p->as.field.base);
        return b ? xasprintf("%s.%s", b, p->as.field.field) : NULL;
    case MP_DEREF:
        return path_of(rc, p->as.deref);
    case MP_INDEX: {
        Expr *ix = p->as.index.index;
        b = path_of(rc, p->as.index.base);
        if (!b || !ix)
            return NULL;
        if (ix->kind == EX_IDENT)
            return xasprintf("%s[%s]", b, ix->as.ident.name);
        if (ix->kind == EX_INT)
            return xasprintf("%s[%lld]", b, ix->as.int_lit.value);
        return NULL;
    }
    }
    return NULL;
}

/* Without the element: a store to m[k] changes m. */
static char *whole(const char *path) {
    return xasprintf("%.*s", (int)strcspn(path, "["), path);
}

static char *root_of(const char *path) {
    return xasprintf("%.*s", (int)strcspn(path, ".["), path);
}

/* A value whose reads are safe at any time: no block is freed under them. */
static int is_scalar(CG *cg, const char *t) {
    if (is_int(t) || is_flt(t) || !strcmp(t, "bool") || !strcmp(t, "until") ||
        !strcmp(t, "duration") || !strcmp(t, "rawptr"))
        return 1;
    if (is_fn(t))
        return 1;
    EnumDef *ed = enum_find_canon(cg, t);
    return ed && !ed->has_payload;
}

/* Handed over by reference, so that both tasks have the same one. */
static int is_shared_kind(CG *cg, const char *t) {
    return t && (is_arr(t) || is_map(t) || struct_type_is_gc(cg, t));
}

/* The one mutex of a gc struct, or NULL. */
static const char *lock_of(CG *cg, const char *t) {
    StructDef *sd = t ? struct_of_type(cg, t) : NULL;
    const char *m = NULL;
    if (!sd || !sd->is_gc)
        return NULL;
    for (int i = 0; i < sd->nfields; i++) {
        if (!is_mutex(sd->ftypes[i]))
            continue;
        if (m)
            return NULL;
        m = sd->fields[i];
    }
    return m;
}

/* ---- Recording -------------------------------------------------------------- */

static Ev *event(RC *rc, EvKind kind, int line) {
    if (!rc->record)
        return NULL;
    Evs *e = &rc->f->evs[rc->block];
    if (e->n == e->cap) {
        e->cap = e->cap ? e->cap * 2 : 8;
        e->v = (Ev *)xrealloc(e->v, (size_t)e->cap * sizeof(Ev));
    }
    Ev *ev = &e->v[e->n++];
    memset(ev, 0, sizeof *ev);
    ev->kind = kind;
    ev->line = line;
    ev->file = rc->file;
    ev->locked = rc->cur.held.n > 0;
    ev->waited = rc->cur.waited;
    return ev;
}

static void touch(RC *rc, const char *path, int write, int line) {
    Ev *ev = path ? event(rc, EV_TOUCH, line) : NULL;
    if (!ev)
        return;
    ev->path = whole(path);
    ev->write = write;
}

/* `p` is read, or written if `write`: note each field on the way that has a
 * mutex beside it. */
static void use_place(RC *rc, MirPlace *p, int write, int quiet, int line) {
    CG *cg = rc->cg;
    if (!p)
        return;
    const char *t = place_ty(rc, p);
    switch (p->kind) {
    case MP_LOCAL:
        break;
    case MP_DEREF:
        use_place(rc, p->as.deref, write, quiet, line);
        return;
    case MP_INDEX: {
        /* A store to an element changes a map, whose table may move. For a
         * list, two tasks may each fill their own part, so it is a read. */
        const char *bt = unwrapped(place_ty(rc, p->as.index.base));
        use_place(rc, p->as.index.base, write && bt && is_map(bt), 0, line);
        return;
    }
    case MP_FIELD: {
        MirPlace *base = p->as.field.base;
        const char *bt = unwrapped(place_ty(rc, base));
        int in_place = bt && !struct_type_is_gc(cg, bt);
        const char *lock = lock_of(cg, bt);
        /* started the tasks, and waited for them: it has the object back */
        int done = rc->f->spawns && rc->cur.waited;
        if (rc->record && lock && t && !is_mutex(t) && !done) {
            char *bp = path_of(rc, base);
            if (bp && !set_has(&rc->cur.fresh, root_of(bp)) &&
                (write || !is_scalar(cg, t))) {
                if (rc->nacc == rc->acccap) {
                    rc->acccap = rc->acccap ? rc->acccap * 2 : 64;
                    rc->acc = (Access *)xrealloc(
                        rc->acc, (size_t)rc->acccap * sizeof(Access));
                }
                Access *a = &rc->acc[rc->nacc++];
                const char *cn = struct_of_type(cg, bt)->canonical;
                a->key = xasprintf("%.*s.%s", (int)strcspn(cn, "["), cn,
                                   p->as.field.field);
                a->field = p->as.field.field;
                a->lock = lock;
                a->write = write;
                a->scalar = is_scalar(cg, t);
                a->fn = rc->f;
                a->held = set_has(&rc->cur.held, xasprintf("%s.%s", bp, lock));
                a->file = rc->file;
                a->line = line;
            }
        }
        /* a field of a plain struct is part of what holds the struct */
        use_place(rc, base, write && in_place, 0, line);
        break;
    }
    }
    if (t && !is_mutex(t) && !is_chan(t) && !quiet &&
        (write || !is_scalar(cg, t)))
        touch(rc, path_of(rc, p), write, line);
}

/* ---- Walking ---------------------------------------------------------------- */

static RFn *fn_of(RC *rc, FuncSig *sig) {
    if (!sig)
        return NULL;
    size_t h = ((size_t)sig >> 4) * 0x9e3779b97f4a7c15ULL >> 20;
    for (;; h++) {
        RFn *f = rc->ht[h & (size_t)rc->htmask];
        if (!f || f->sig == sig)
            return f;
    }
}

static void walk(RC *rc, Expr *e);

static MirPlace *expr_place(RC *rc, Expr *e) {
    if (!e || (e->kind != EX_IDENT && e->kind != EX_FIELD &&
               e->kind != EX_INDEX && e->kind != EX_UNARY))
        return NULL;
    if (e->kind == EX_UNARY && e->as.unary.op[0] == '&')
        e = e->as.unary.operand;
    return mir_as_place(rc->cg, e);
}

static char *expr_path(RC *rc, Expr *e) { return path_of(rc, expr_place(rc, e)); }

/* The indexes and calls inside a place are evaluated too. */
static void walk_inner(RC *rc, Expr *e) {
    for (; e;) {
        if (e->kind == EX_FIELD) {
            e = e->as.field.base;
        } else if (e->kind == EX_INDEX) {
            walk(rc, e->as.index.index);
            e = e->as.index.base;
        } else if (e->kind == EX_UNARY) {
            e = e->as.unary.operand;
        } else {
            if (e->kind != EX_IDENT)
                walk(rc, e);
            return;
        }
    }
}

/* Another task may have `path`'s object from here on. */
static void publish(RC *rc, const char *path) {
    if (path)
        set_del(&rc->cur.fresh, root_of(path));
}

/* "s.lock" in the caller, for a parameter given `arg`: "p.lock". */
static void to_callee(Set *out, const Set *held, const char *arg,
                      const char *param) {
    for (int i = 0; arg && i < held->n; i++) {
        const char *rest = path_under(held->v[i], arg);
        if (rest)
            set_add(out, xasprintf("%s%s", param, rest));
    }
}

static char *to_caller(RFn *callee, char **args, int nargs, const char *path) {
    for (int i = 0; i < nargs && i < callee->fn->nlocals; i++) {
        const char *rest = path_under(path, callee->fn->locals[i].name);
        if (rest)
            return args[i] ? xasprintf("%s%s", args[i], rest) : NULL;
    }
    return NULL;
}

static void enter(RC *rc, RFn *callee, char **args, int nargs, int spawned) {
    State s = {0};
    callee->called = callee->live = 1;
    if (!spawned) {
        if (rc->cur.held.n)
            set_add(&s.held, SOME_LOCK);
        for (int i = 0; i < nargs && i < callee->fn->nlocals; i++) {
            const char *pn = callee->fn->locals[i].name;
            to_callee(&s.held, &rc->cur.held, args[i], pn);
            if (args[i] && set_has(&rc->cur.fresh, args[i]))
                set_add(&s.fresh, pn);
        }
    }
    state_meet(&callee->next, &s);
}

static FuncSig *callee_of(RC *rc, Expr *e, Expr **recv) {
    CG *cg = rc->cg;
    char *left, *right;
    *recv = NULL;
    if (e->kind == EX_METHOD) {
        MirPlace *p = expr_place(rc, e->as.method.recv);
        const char *t = p ? place_ty(rc, p) : e->as.method.recv->inf_ty;
        StructDef *sd = t ? struct_of_type(cg, unwrapped(t)) : NULL;
        *recv = e->as.method.recv;
        return sd ? method_find(cg, sd, e->as.method.name, e->line) : NULL;
    }
    if (!e->as.call.name || e->as.call.callee || e->as.call.enum_ty)
        return NULL;
    if (split_dotted(e->as.call.name, &left, &right)) {
        const char *pkg = import_try(cg, left);
        if (pkg) {
            FuncSig *sig = sig_find_in(cg, pkg, right);
            return sig ? sig : generic_call_sig(cg, pkg, right, e);
        }
        Expr *r = (Expr *)xmalloc(sizeof(Expr));
        memset(r, 0, sizeof *r);
        r->kind = EX_IDENT;
        r->line = e->line;
        r->as.ident.name = left;
        *recv = r;
        int i = local_find(rc, left);
        const char *t = i < 0 ? NULL : rc->f->fn->locals[i].ty;
        StructDef *sd = t ? struct_of_type(cg, unwrapped(t)) : NULL;
        if (sd && field_ty(cg, unwrapped(t), right))
            return NULL; /* a function kept in a field */
        return sd ? method_find(cg, sd, right, e->line) : NULL;
    }
    if (local_find(rc, e->as.call.name) >= 0)
        return NULL;
    FuncSig *sig = sig_find_in(cg, cg->cur_pkg, e->as.call.name);
    return sig ? sig : generic_call_sig(cg, cg->cur_pkg, e->as.call.name, e);
}

static void walk_args(RC *rc, Expr **args, int n) {
    for (int i = 0; i < n; i++)
        walk(rc, args[i]);
}

/* Returns 1 if `e` calls a builtin that this has dealt with. */
static int walk_builtin(RC *rc, Expr *e) {
    const char *name = e->as.call.name;
    Expr **args = e->as.call.args;
    int n = e->as.call.nargs;
    if (!name || e->as.call.callee || !is_builtin_name(name) ||
        local_find(rc, name) >= 0)
        return 0;
    if (!strcmp(name, "mutex_lock") && n == 1) {
        char *p = expr_path(rc, args[0]);
        walk_inner(rc, args[0]);
        set_add(&rc->cur.held, p ? p : SOME_LOCK);
        return 1;
    }
    if (!strcmp(name, "mutex_unlock") && n == 1) {
        char *p = expr_path(rc, args[0]);
        walk_inner(rc, args[0]);
        if (p) {
            set_del(&rc->cur.held, p);
            set_add(&rc->f->released, p);
        } else {
            set_del(&rc->cur.held, SOME_LOCK);
        }
        return 1;
    }
    if ((!strcmp(name, "push") || !strcmp(name, "pop") ||
         !strcmp(name, "del")) && n > 0) {
        MirPlace *p = expr_place(rc, args[0]);
        if (p) {
            walk_inner(rc, args[0]);
            use_place(rc, p, 1, 0, e->line);
            walk_args(rc, args + 1, n - 1);
            return 1;
        }
    }
    walk_args(rc, args, n);
    if (!strcmp(name, "chan_send") && n == 2)
        publish(rc, expr_path(rc, args[1]));
    if (!strcmp(name, "chan_recv") || !strcmp(name, "join_wait")) {
        rc->cur.waited = 1;
        event(rc, EV_WAIT, e->line);
    }
    return 1;
}

static void walk_call(RC *rc, Expr *e, int spawned) {
    Expr *recv, **args;
    int n;
    if (e->kind == EX_CALL && walk_builtin(rc, e))
        return;
    FuncSig *sig = callee_of(rc, e, &recv);
    RFn *callee = fn_of(rc, sig);
    if (e->kind == EX_METHOD) {
        args = e->as.method.args;
        n = e->as.method.nargs;
    } else {
        args = e->as.call.args;
        n = e->as.call.nargs;
        if (e->as.call.callee)
            walk(rc, e->as.call.callee);
    }
    int off = recv != NULL, total = n + off;
    char **paths = (char **)xmalloc((size_t)(total + 1) * sizeof(char *));
    const char **names =
        (const char **)xmalloc((size_t)(total + 1) * sizeof(char *));
    paths[0] = NULL;
    names[0] = recv && recv->kind == EX_IDENT ? recv->as.ident.name : NULL;
    if (recv) {
        MirPlace *p = expr_place(rc, recv);
        int mut = sig && sig->nparams && !strncmp(sig->param_slang[0], "&mut", 4);
        walk_inner(rc, recv);
        use_place(rc, p, mut, callee != NULL, e->line);
        paths[0] = path_of(rc, p);
    }
    for (int i = 0; i < n; i++) {
        /* What a callee does with an argument is counted there: giving it a
         * whole object is not itself a use of what is in the object. */
        MirPlace *p = expr_place(rc, args[i]);
        paths[i + off] = path_of(rc, p);
        names[i + off] =
            args[i]->kind == EX_IDENT ? args[i]->as.ident.name : NULL;
        if (!p) {
            walk(rc, args[i]);
            continue;
        }
        walk_inner(rc, args[i]);
        use_place(rc, p, args[i]->kind == EX_UNARY &&
                             !strcmp(args[i]->as.unary.op, "&mut"),
                  callee != NULL || spawned, args[i]->line);
        const char *t = place_ty(rc, p);
        if (!t && args[i]->kind == EX_IDENT)
            walk(rc, args[i]); /* a function, given as a value */
    }
    if (spawned)
        for (int i = 0; i < total; i++)
            publish(rc, paths[i]);
    if (!callee)
        return;
    enter(rc, callee, paths, total, spawned);
    Ev *ev = event(rc, spawned ? EV_SPAWN : EV_CALL, e->line);
    if (ev) {
        ev->callee = callee;
        ev->args = paths;
        ev->names = names;
        ev->nargs = total;
    }
    if (spawned) {
        rc->f->spawns = 1;
        callee->root = 1;
        return;
    }
    for (int i = 0; i < total && i < 64; i++)
        if (callee->publishes >> i & 1)
            publish(rc, paths[i]);
    for (int i = 0; i < callee->released.n; i++) {
        char *p = to_caller(callee, paths, total, callee->released.v[i]);
        if (p && !set_has(&callee->acquired, callee->released.v[i])) {
            set_del(&rc->cur.held, p);
            set_add(&rc->f->released, p);
        }
    }
    for (int i = 0; i < callee->acquired.n; i++) {
        char *p = to_caller(callee, paths, total, callee->acquired.v[i]);
        if (p)
            set_add(&rc->cur.held, p);
    }
    if (callee->waits) {
        rc->cur.waited = 1;
        event(rc, EV_WAIT, e->line);
    }
}

/* A function named as a value may be called from anywhere. */
static void fn_value(RC *rc, const char *name) {
    char *left, *right;
    const char *pkg = rc->cg->cur_pkg;
    if (split_dotted(name, &left, &right)) {
        pkg = import_try(rc->cg, left);
        name = right;
    }
    RFn *f = pkg ? fn_of(rc, sig_find_in(rc->cg, pkg, name)) : NULL;
    if (f)
        f->root = f->live = 1;
}

static void walk(RC *rc, Expr *e) {
    if (!e)
        return;
    switch (e->kind) {
    case EX_IDENT:
    case EX_FIELD:
    case EX_INDEX: {
        MirPlace *p = mir_as_place(rc->cg, e);
        walk_inner(rc, e);
        if (!p)
            return;
        if (e->kind == EX_IDENT && p->kind == MP_LOCAL &&
            local_find(rc, p->as.local) < 0) {
            if (e->as.ident.gsig) {
                RFn *f = fn_of(rc, (FuncSig *)e->as.ident.gsig);
                if (f)
                    f->root = f->live = 1;
            }
            fn_value(rc, e->as.ident.name);
            return;
        }
        use_place(rc, p, 0, 0, e->line);
        return;
    }
    case EX_UNARY: {
        MirPlace *p = expr_place(rc, e);
        if (p) {
            walk_inner(rc, e);
            use_place(rc, p, !strcmp(e->as.unary.op, "&mut"), 0, e->line);
        } else {
            walk(rc, e->as.unary.operand);
        }
        return;
    }
    case EX_BINARY:
        walk(rc, e->as.binary.lhs);
        walk(rc, e->as.binary.rhs);
        return;
    case EX_CAST:
        walk(rc, e->as.cast.operand);
        return;
    case EX_SLICE:
        walk(rc, e->as.slice.base);
        walk(rc, e->as.slice.start);
        walk(rc, e->as.slice.end);
        return;
    case EX_LIST:
        walk_args(rc, e->as.list.elems, e->as.list.nelems);
        return;
    case EX_MAPLIT:
        walk_args(rc, e->as.maplit.keys, e->as.maplit.npairs);
        walk_args(rc, e->as.maplit.vals, e->as.maplit.npairs);
        return;
    case EX_STRUCTLIT:
        walk_args(rc, e->as.structlit.vals, e->as.structlit.nfields);
        return;
    case EX_CALL:
    case EX_METHOD:
        walk_call(rc, e, 0);
        return;
    case EX_SPAWN:
        walk_call(rc, e->as.spawn.call, 1);
        return;
    default:
        return; /* a literal; a switch is lowered to branches */
    }
}

static void walk_rvalue(RC *rc, MirRvalue *r) {
    if (!r)
        return;
    if (r->kind == MR_EXPR) {
        walk(rc, r->expr);
        return;
    }
    if (r->place->kind == MP_LOCAL && local_find(rc, r->place->as.local) < 0) {
        fn_value(rc, r->place->as.local);
        return;
    }
    use_place(rc, r->place, r->kind == MR_REFMUT, 0, r->line);
}

/* Does this give an object that only this task has, on its own or in an ok()
 * or some()? -1 if it gives no object at all: an err() or none. */
static int makes_fresh_expr(RC *rc, Expr *e) {
    Expr *recv;
    if (e->kind == EX_STRUCTLIT)
        return 1;
    if (e->kind == EX_IDENT) {
        if (!strcmp(e->as.ident.name, "none"))
            return -1;
        return set_has(&rc->cur.fresh, expr_path(rc, e));
    }
    if (e->kind != EX_CALL && e->kind != EX_METHOD)
        return 0;
    if (e->kind == EX_CALL && e->as.call.name && e->as.call.nargs == 1) {
        if (!strcmp(e->as.call.name, "err"))
            return -1;
        if (!strcmp(e->as.call.name, "ok") || !strcmp(e->as.call.name, "some"))
            return makes_fresh_expr(rc, e->as.call.args[0]);
    }
    RFn *f = fn_of(rc, callee_of(rc, e, &recv));
    return f && f->returns_fresh;
}

static int makes_fresh(RC *rc, MirRvalue *r) {
    if (!r)
        return 0;
    if (r->kind == MR_EXPR)
        return makes_fresh_expr(rc, r->expr);
    if (r->kind != MR_USE || r->place->kind != MP_LOCAL)
        return 0;
    if (!strcmp(r->place->as.local, "none"))
        return -1;
    return set_has(&rc->cur.fresh, path_of(rc, r->place));
}

/* `x = mutex_trylock(m)`, or its negation: the branch on x tells. */
static void note_trylock(RC *rc, MirStmt *s) {
    Expr *e = s->src->kind == MR_EXPR ? s->src->expr : NULL;
    int not = 0;
    while (e && e->kind == EX_UNARY && !strcmp(e->as.unary.op, "!")) {
        not = !not;
        e = e->as.unary.operand;
    }
    if (!e || e->kind != EX_CALL || !e->as.call.name || !s->dest ||
        strcmp(e->as.call.name, "mutex_trylock") || e->as.call.nargs != 1)
        return;
    rc->try_tmp = path_of(rc, s->dest);
    rc->try_lock = expr_path(rc, e->as.call.args[0]);
    rc->try_not = not;
}

static void walk_stmt(RC *rc, MirStmt *s) {
    rc->scope = s->scope;
    if (s->file)
        rc->file = s->file;
    if (s->spawn) {
        walk_call(rc, s->src->expr, 1);
        return;
    }
    walk_rvalue(rc, s->src);
    if (s->kind != MS_ASSIGN || !s->dest)
        return;
    int fresh = makes_fresh(rc, s->src) > 0;
    char *dp = path_of(rc, s->dest);
    if (s->dest->kind != MP_LOCAL) {
        /* a number or a bool set to a constant, `c.closed = true`: tasks that
         * both do it agree */
        const char *dt = place_ty(rc, s->dest);
        int flag = dt && is_scalar(rc->cg, dt) && s->src->kind == MR_EXPR &&
                   (s->src->expr->kind == EX_BOOL ||
                    s->src->expr->kind == EX_INT);
        use_place(rc, s->dest, 1, flag, s->line);
        /* stored where another task may find it */
        if (s->src->kind == MR_USE &&
            !(dp && set_has(&rc->cur.fresh, root_of(dp))))
            publish(rc, path_of(rc, s->src->place));
    }
    int li = s->dest->kind == MP_LOCAL ? local_find(rc, s->dest->as.local) : -1;
    if (!dp || (li >= 0 && rc->f->alias[li]))
        return; /* another name for a place: nothing changed */
    set_drop_under(&rc->cur.held, dp);
    set_del(&rc->cur.fresh, dp);
    if (li >= 0 && fresh)
        set_add(&rc->cur.fresh, dp);
    note_trylock(rc, s);
    Ev *ev = event(rc, EV_DEF, s->line);
    if (ev)
        ev->path = dp;
}

/* ---- One function ------------------------------------------------------------ */

static int assigns_field(MirFn *fn, const char *field) {
    for (int b = 0; b < fn->nblocks; b++)
        for (int i = 0; i < fn->blocks[b].nstmts; i++) {
            MirPlace *d = fn->blocks[b].stmts[i]->dest;
            if (d && d->kind == MP_FIELD && !strcmp(d->as.field.field, field))
                return 1;
        }
    return 0;
}

/* Can `p` be another name for a place while the function runs? */
static int steady(MirFn *fn, MirPlace *p) {
    switch (p->kind) {
    case MP_LOCAL:
        return 1;
    case MP_DEREF:
        return steady(fn, p->as.deref);
    case MP_FIELD:
        return !assigns_field(fn, p->as.field.field) &&
               steady(fn, p->as.field.base);
    default:
        return 0;
    }
}

/* `let m = s.lock;` makes m another name for s.lock, if m is never given
 * anything else. */
static void find_aliases(RC *rc, RFn *f) {
    MirFn *fn = f->fn;
    size_t n = (size_t)(fn->nlocals ? fn->nlocals : 1);
    MirStmt **only = (MirStmt **)xmalloc(n * sizeof(MirStmt *));
    int *count = (int *)xmalloc(n * sizeof(int));
    memset(only, 0, n * sizeof(MirStmt *));
    memset(count, 0, n * sizeof(int));
    index_locals(f);
    f->alias = (char **)xmalloc(n * sizeof(char *));
    memset(f->alias, 0, n * sizeof(char *));
    rc->f = f;
    for (int i = 0; f->sig && i < f->sig->nparams && i < fn->nlocals; i++)
        count[i] = 1;
    for (int b = 0; b < fn->nblocks; b++) {
        MirTerm *t = &fn->blocks[b].term;
        f->selects |= fn->blocks[b].from != 0;
        for (int i = 0; i < fn->blocks[b].nstmts; i++) {
            MirStmt *s = fn->blocks[b].stmts[i];
            if (s->kind != MS_ASSIGN || !s->dest || s->dest->kind != MP_LOCAL)
                continue;
            rc->scope = s->scope;
            int l = local_find(rc, s->dest->as.local);
            if (l >= 0) {
                count[l]++;
                only[l] = s;
            }
        }
        if (t->kind == MT_FOR_IN) {
            rc->scope = fn->scopes ? t->scope : 0;
            for (int k = 0; k < 2; k++) {
                const char *nm = k ? t->name2 : t->name;
                int l = nm ? local_find(rc, nm) : -1;
                if (l >= 0)
                    count[l] += 2;
            }
        }
    }
    /* a name can stand for another name: go on until none is added */
    for (int more = 1; more;) {
        more = 0;
        for (int l = 0; l < fn->nlocals; l++) {
            MirStmt *s = only[l];
            if (count[l] != 1 || !s || f->alias[l] || !s->src ||
                s->src->kind == MR_EXPR || !fn->locals[l].ty ||
                !steady(fn, s->src->place))
                continue;
            const char *t = unwrapped(fn->locals[l].ty);
            if (!is_mutex(t) && !is_shared_kind(rc->cg, t))
                continue;
            rc->scope = s->scope;
            MirPlace *r = s->src->place;
            while (r->kind != MP_LOCAL)
                r = r->kind == MP_FIELD ? r->as.field.base : r->as.deref;
            int rl = local_find(rc, r->as.local);
            /* the place it names must stay what it was */
            if (rl < 0 || rl == l || count[rl] != 1)
                continue;
            char *p = path_of(rc, s->src->place);
            if (!p || path_under(p, f->key[l]))
                continue;
            f->alias[l] = p;
            more = 1;
        }
    }
    free(only);
    free(count);
}

static int succs_of(MirTerm *t, int *out) {
    switch (t->kind) {
    case MT_GOTO:
        out[0] = t->target;
        return 1;
    case MT_IF:
    case MT_FOR_IN:
        out[0] = t->then_bb;
        out[1] = t->else_bb;
        return 2;
    default:
        return 0;
    }
}

/* Walk block b from its entry state; leaves the state at its end. */
static void walk_block(RC *rc, RFn *f, int b) {
    MirBlock *bb = &f->fn->blocks[b];
    rc->block = b;
    rc->cur = state_copy(&f->in[b]);
    rc->try_tmp = NULL;
    for (int i = 0; i < bb->nstmts; i++)
        walk_stmt(rc, bb->stmts[i]);
    MirTerm *t = &bb->term;
    rc->scope = t->scope;
    if (t->kind == MT_RETURN)
        walk_rvalue(rc, t->ret);
    if (t->kind == MT_FOR_IN) {
        walk_rvalue(rc, t->iter);
        for (int k = 0; k < 2; k++) {
            const char *nm = k ? t->name2 : t->name;
            int l = nm ? local_find(rc, nm) : -1;
            if (l < 0)
                continue;
            char *key = f->key[l];
            set_drop_under(&rc->cur.held, key);
            set_del(&rc->cur.fresh, key);
            Ev *ev = event(rc, EV_DEF, t->line);
            if (ev)
                ev->path = key;
        }
    }
}

static void walk_fn(RC *rc, RFn *f) {
    MirFn *fn = f->fn;
    CG *cg = rc->cg;
    State exit = {.top = 1};
    int ret_fresh = 1, rets = 0, succ[2];
    rc->f = f;
    rc->file = f->sig ? f->sig->file : NULL;
    cg->cur_pkg = fn->pkg;
    cg->tenv = (TypeEnv *)fn->tenv;
    for (int b = 0; b < fn->nblocks; b++) {
        memset(&f->in[b], 0, sizeof(State));
        f->in[b].top = b != 0;
        f->dirty[b] = b == 0;
    }
    f->in[0] = state_copy(&f->entry);
    f->in[0].top = 0;
    f->released.n = 0;
    int record = rc->record;
    for (int pass = 0, more = 1; more || pass == 0; pass++) {
        more = 0;
        rc->record = 0;
        for (int b = 0; b < fn->nblocks; b++) {
            MirBlock *bb = &fn->blocks[b];
            if (!f->dirty[b])
                continue;
            f->dirty[b] = 0;
            walk_block(rc, f, b);
            int ns = succs_of(&bb->term, succ);
            for (int k = 0; k < ns; k++) {
                State out = rc->cur;
                if (rc->try_tmp && rc->try_lock && bb->term.kind == MT_IF) {
                    char *c = path_of(rc, bb->term.cond);
                    if (c && !strcmp(c, rc->try_tmp) && (k == 0) != rc->try_not) {
                        out = state_copy(&rc->cur);
                        set_add(&out.held, rc->try_lock);
                    }
                }
                if (state_meet(&f->in[succ[k]], &out))
                    more = f->dirty[succ[k]] = 1;
            }
            /* a select's arms start from where it was reached */
            for (int k = b + 1; f->selects && k < fn->nblocks; k++) {
                if (fn->blocks[k].from != b + 1)
                    continue;
                State out = state_copy(&rc->cur);
                out.waited = 1;
                if (state_meet(&f->in[k], &out))
                    more = f->dirty[k] = 1;
            }
        }
        if (pass > 50)
            break;
    }
    rc->record = record;
    f->waits = 0;
    for (int b = 0; b < fn->nblocks; b++) {
        if (f->in[b].top)
            continue;
        if (rc->record && fn->blocks[b].from) {
            rc->f = f;
            rc->block = b;
            event(rc, EV_WAIT, fn->blocks[b].term.line);
        }
        walk_block(rc, f, b);
        if (fn->blocks[b].term.kind != MT_RETURN)
            continue;
        MirRvalue *r = fn->blocks[b].term.ret;
        int made = makes_fresh(rc, r);
        rets += made > 0;
        ret_fresh = ret_fresh && made;
        f->waits |= rc->cur.waited && !f->in[0].waited;
        state_meet(&exit, &rc->cur);
        for (int i = 0; f->sig && i < f->sig->nparams && i < 64; i++)
            if (set_has(&f->in[0].fresh, fn->locals[i].name) &&
                !set_has(&rc->cur.fresh, fn->locals[i].name))
                f->publishes |= 1ULL << i;
    }
    f->returns_fresh = rets && ret_fresh;
    f->acquired.n = 0;
    for (int i = 0; !exit.top && i < exit.held.n; i++)
        if (!set_has(&f->in[0].held, exit.held.v[i]) ||
            set_has(&f->released, exit.held.v[i]))
            set_add(&f->acquired, exit.held.v[i]);
}

/* ---- Warnings ---------------------------------------------------------------- */

typedef struct {
    const char *file;
    int line;
    char *msg;
} Warning;

static Warning *warnings;
static int nwarnings;

static void warn(const char *file, int line, const char *fmt, ...)
    __attribute__((format(printf, 3, 4)));

static void warn(const char *file, int line, const char *fmt, ...) {
    char msg[2048];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof msg, fmt, ap);
    va_end(ap);
    warnings = (Warning *)xrealloc(warnings,
                                   (size_t)(nwarnings + 1) * sizeof(Warning));
    warnings[nwarnings++] = (Warning){file, line, xstrdup(msg)};
}

static int by_line(const void *a, const void *b) {
    const Warning *x = (const Warning *)a, *y = (const Warning *)b;
    int c = strcmp(x->file, y->file);
    if (!c)
        c = x->line - y->line;
    return c ? c : strcmp(x->msg, y->msg);
}

/* In the order of the source, and once: the copies of a generic function
 * each find the same. */
static void show_warnings(void) {
    if (nwarnings)
        qsort(warnings, (size_t)nwarnings, sizeof(Warning), by_line);
    for (int i = 0; i < nwarnings; i++)
        if (!i || by_line(&warnings[i - 1], &warnings[i]))
            diag_warn(warnings[i].file, warnings[i].line, "%s",
                      warnings[i].msg);
    nwarnings = 0;
}

/* ---- Rule 1 -------------------------------------------------------------------- */

/* A comment on the line, `// unguarded: <why>`, says it is meant. */
static int excused(const char *file, int line) {
    static const char *cached;
    static char **lines;
    static int nlines;
    if (!file || line < 1)
        return 0;
    if (!cached || strcmp(cached, file)) {
        FILE *in = fopen(file, "r");
        if (!in)
            return 0;
        size_t cap = 0;
        char *buf = NULL;
        cached = xstrdup(file);
        nlines = 0;
        while (getline(&buf, &cap, in) >= 0) {
            lines = (char **)xrealloc(lines,
                                      (size_t)(nlines + 1) * sizeof(char *));
            lines[nlines++] = xstrdup(buf);
        }
        free(buf);
        fclose(in);
    }
    if (line > nlines)
        return 0;
    const char *c = strstr(lines[line - 1], "// unguarded:");
    if (!c)
        return 0;
    c += strlen("// unguarded:");
    return c[strspn(c, " \t\r\n")] != '\0';
}

static int warn_level = 0;

void codegen_set_warn_races(int level) { warn_level = level; }

/* The standard library is not the user's to change. */
static int muted(const char *file) {
    static char *root;
    char real[PATH_MAX];
    if (!file)
        return 1;
    if (warn_level > 1)
        return 0;
    if (!root) {
        char *r = slang_stdlib_root();
        root = r ? r : xstrdup("");
    }
    size_t n = strlen(root);
    const char *f = realpath(file, real) ? real : file;
    return n && !strncmp(f, root, n) && f[n] == '/';
}

/* "main.sl:6", or the bare line for the file the message is about. */
static const char *where(const char *file, int line, const char *from) {
    if (!file || (from && !strcmp(file, from)))
        return xasprintf("line %d", line);
    const char *s = strrchr(file, '/');
    return xasprintf("%s:%d", s ? s + 1 : file, line);
}

static int by_key(const void *a, const void *b) {
    const Access *x = (const Access *)a, *y = (const Access *)b;
    int c = strcmp(x->key, y->key);
    if (!c)
        c = strcmp(x->file ? x->file : "", y->file ? y->file : "");
    if (!c)
        c = x->line - y->line;
    return c ? c : y->write - x->write;
}

/* A field belongs to the mutex if it is written with it held. For a number
 * or a bool most writes must be: a connection that one task uses at a time
 * still takes its mutex to be closed, and a wrong guess there warns about
 * something that cannot corrupt memory. */
static void report_guarded(RC *rc) {
    if (rc->nacc)
        qsort(rc->acc, (size_t)rc->nacc, sizeof(Access), by_key);
    for (int i = 0, j; i < rc->nacc; i = j) {
        Access *g = NULL;
        int held = 0, bare = 0;
        for (j = i; j < rc->nacc && !strcmp(rc->acc[j].key, rc->acc[i].key);
             j++) {
            Access *a = &rc->acc[j];
            if (!a->write)
                continue;
            if (a->held && !g)
                g = a;
            held += a->held;
            bare += !a->held;
        }
        if (!g || (g->scalar && held < 2 * bare))
            continue;
        for (int k = i; k < j; k++) {
            Access *a = &rc->acc[k];
            int told = 0;
            if (a->held || muted(a->file) || excused(a->file, a->line))
                continue;
            for (int q = i; q < k; q++) /* one for each function */
                told |= !rc->acc[q].held && rc->acc[q].fn == a->fn &&
                        !excused(rc->acc[q].file, rc->acc[q].line);
            if (told)
                continue;
            warn(a->file, a->line,
                      "'%s' is %s without '%s', which is held where it is "
                      "written at %s; another task may be using it",
                      a->field, a->write ? "written" : "read", a->lock,
                      where(g->file, g->line, a->file));
        }
    }
}

/* ---- Rule 2 -------------------------------------------------------------------- */

static int param_index(RFn *f, const char *path, const char **rel) {
    for (int i = 0; f->sig && i < f->sig->nparams && i < f->fn->nlocals; i++) {
        *rel = path_under(path, f->fn->locals[i].name);
        if (*rel)
            return i;
    }
    return -1;
}

static int add_touch(RFn *f, int param, const char *rel, int write, int waited,
                     const char *file, int line) {
    for (int i = 0; i < f->ntouch; i++) {
        Touch *t = &f->touch[i];
        if (t->param == param && t->write == write && t->waited == waited &&
            !strcmp(t->rel, rel))
            return 0;
    }
    if (f->ntouch >= 256)
        return 0;
    if (f->ntouch == f->touchcap) {
        f->touchcap = f->touchcap ? f->touchcap * 2 : 8;
        f->touch = (Touch *)xrealloc(f->touch,
                                     (size_t)f->touchcap * sizeof(Touch));
    }
    f->touch[f->ntouch++] =
        (Touch){param, xstrdup(rel), write, waited, file, line};
    return 1;
}

/* What each function does, unlocked, to what its parameters lead to. */
static void gather_touches(RC *rc) {
    for (int more = 1, round = 0; more && round < 20; round++) {
        more = 0;
        for (int i = 0; i < rc->n; i++) {
            RFn *f = &rc->fns[i];
            for (int b = 0; b < f->fn->nblocks; b++)
                for (int k = 0; k < f->evs[b].n; k++) {
                    Ev *ev = &f->evs[b].v[k];
                    const char *rel;
                    int p;
                    if (ev->locked)
                        continue;
                    if (ev->kind == EV_TOUCH && !round &&
                        (p = param_index(f, ev->path, &rel)) >= 0)
                        more |= add_touch(f, p, rel, ev->write, ev->waited,
                                          ev->file, ev->line);
                    if (ev->kind != EV_CALL)
                        continue;
                    for (int t = 0; t < ev->callee->ntouch; t++) {
                        Touch *c = &ev->callee->touch[t];
                        if (c->param >= ev->nargs || !ev->args[c->param])
                            continue;
                        char *path = whole(xasprintf(
                            "%s%s", ev->args[c->param], c->rel));
                        if ((p = param_index(f, path, &rel)) >= 0)
                            more |= add_touch(f, p, rel, c->write,
                                              c->waited || ev->waited, c->file,
                                              c->line);
                    }
                }
        }
    }
}

typedef struct {
    RC *rc;
    RFn *f;
    Ev *spawn;
    int arg;
    const char *path;
    unsigned char *seen;
    int done;
} Search;

static const char *display_name(const char *path) {
    return xasprintf("%.*s", (int)strcspn(path, "\x01"), path);
}

static const char *plain_fn(RFn *f) {
    const char *n = f->fn->name, *dot = strrchr(n, '.');
    return dot && !strchr(dot, ']') ? dot + 1 : n;
}

/* `w`, made by the task `by`, meets the use on `line`. */
static void found(Search *s, Touch *w, RFn *by, int line, const char *file,
                  int again) {
    s->done = 1;
    /* what the standard library does inside is not the user's to change */
    if (muted(file) || muted(w->file) || excused(file, line) ||
        excused(w->file, w->line) || excused(s->spawn->file, s->spawn->line))
        return;
    const char *name = s->spawn->names[s->arg];
    if (!name)
        name = display_name(s->path);
    if (again)
        warn(file, line,
                  "'%s' goes to several tasks, and '%s' changes it at %s "
                  "without a mutex",
                  name, plain_fn(by), where(w->file, w->line, file));
    else if (by == s->spawn->callee)
        warn(file, line,
                  "'%s' is used here while the task '%s', started on line %d, "
                  "may be changing it at %s without a mutex",
                  name, plain_fn(by), s->spawn->line,
                  where(w->file, w->line, file));
    else
        warn(file, line,
                  "'%s' is changed here while the task '%s', started on line "
                  "%d, may be using it; neither holds a mutex",
                  name, plain_fn(s->spawn->callee), s->spawn->line);
}

/* The spawned task's unlocked uses against another's of the same value. */
static void against(Search *s, RFn *other, int arg, Ev *at, int spawned) {
    RFn *t = s->spawn->callee;
    int same = other == t && arg == s->arg;
    for (int i = 0; !s->done && i < t->ntouch; i++) {
        Touch *a = &t->touch[i];
        if (a->param != s->arg || (a->waited && !same))
            continue;
        for (int k = 0; !s->done && k < other->ntouch; k++) {
            Touch *b = &other->touch[k];
            if (b->param != arg || (b->waited && !same) ||
                strcmp(a->rel, b->rel) || !(a->write || b->write))
                continue;
            found(s, a->write ? a : b, a->write ? t : other, at->line,
                  at->file, spawned);
        }
    }
}

/* Follow the code after the spawn until it waits or the name changes. */
static void search(Search *s, int b, int from) {
    Evs *evs = &s->f->evs[b];
    for (int k = from; k < evs->n && !s->done; k++) {
        Ev *ev = &evs->v[k];
        const char *rel;
        switch (ev->kind) {
        case EV_WAIT:
            return;
        case EV_DEF:
            if (path_under(s->path, ev->path))
                return;
            break;
        case EV_TOUCH:
            if (ev->locked || !(rel = path_under(ev->path, s->path)))
                break;
            for (int i = 0; !s->done && i < s->spawn->callee->ntouch; i++) {
                Touch *t = &s->spawn->callee->touch[i];
                if (t->param == s->arg && !t->waited && !strcmp(t->rel, rel) &&
                    (t->write || ev->write))
                    found(s, t, t->write ? s->spawn->callee : NULL, ev->line,
                          ev->file, 0);
            }
            break;
        case EV_CALL:
        case EV_SPAWN:
            for (int i = 0; i < ev->nargs && !s->done; i++)
                if (ev->args[i] && !strcmp(ev->args[i], s->path) &&
                    (ev->kind == EV_SPAWN || !ev->locked))
                    against(s, ev->callee, i, ev, ev->kind == EV_SPAWN);
            break;
        }
    }
    if (s->done)
        return;
    int succ[2], ns = succs_of(&s->f->fn->blocks[b].term, succ);
    for (int k = 0; k < ns; k++)
        if (!s->seen[succ[k]]) {
            s->seen[succ[k]] = 1;
            search(s, succ[k], 0);
        }
}

static void report_unlocked(RC *rc) {
    for (int i = 0; i < rc->n; i++) {
        RFn *f = &rc->fns[i];
        for (int b = 0; b < f->fn->nblocks; b++)
            for (int k = 0; k < f->evs[b].n; k++) {
                Ev *ev = &f->evs[b].v[k];
                if (ev->kind != EV_SPAWN)
                    continue;
                for (int a = 0; a < ev->nargs; a++) {
                    if (!ev->args[a] || strchr(ev->args[a], '['))
                        continue;
                    Search s = {.rc = rc, .f = f, .spawn = ev, .arg = a,
                                .path = ev->args[a]};
                    s.seen = (unsigned char *)xmalloc((size_t)f->fn->nblocks);
                    memset(s.seen, 0, (size_t)f->fn->nblocks);
                    search(&s, b, k + 1);
                    free(s.seen);
                }
            }
    }
}

/* ---- The whole program ------------------------------------------------------------ */

void compute_races(CG *cg, int main_index) {
    RC rc = {.cg = cg};
    const char *saved_pkg = cg->cur_pkg, *saved_file = diag_file;
    (void)main_index;
    if (!warn_level)
        return;
    rc.n = cg->mirs.count;
    rc.fns = (RFn *)xmalloc((size_t)(rc.n + 1) * sizeof(RFn));
    memset(rc.fns, 0, (size_t)(rc.n + 1) * sizeof(RFn));
    int cap = 64;
    while (cap < rc.n * 2)
        cap *= 2;
    rc.htmask = cap - 1;
    rc.ht = (RFn **)xmalloc((size_t)cap * sizeof(RFn *));
    memset(rc.ht, 0, (size_t)cap * sizeof(RFn *));
    for (int i = 0; i < rc.n; i++) {
        RFn *f = &rc.fns[i];
        f->fn = cg->mirs.items[i];
        f->sig = (FuncSig *)f->fn->sig;
        f->entry.top = 1;
        f->root = !f->sig;
        f->live = !f->sig || f->sig->is_pub;
        size_t nb = (size_t)(f->fn->nblocks ? f->fn->nblocks : 1);
        f->in = (State *)xmalloc(nb * sizeof(State));
        f->evs = (Evs *)xmalloc(nb * sizeof(Evs));
        f->dirty = (unsigned char *)xmalloc(nb);
        memset(f->in, 0, nb * sizeof(State));
        memset(f->evs, 0, nb * sizeof(Evs));
        cg->cur_pkg = f->fn->pkg;
        cg->tenv = (TypeEnv *)f->fn->tenv;
        find_aliases(&rc, f);
        if (!f->sig)
            continue;
        size_t h = ((size_t)f->sig >> 4) * 0x9e3779b97f4a7c15ULL >> 20;
        while (rc.ht[h & (size_t)rc.htmask])
            h++;
        rc.ht[h & (size_t)rc.htmask] = f;
    }
    /* What a function is entered with depends on its callers, and what a call
     * leaves behind on the callee: go round until neither changes. */
    for (int round = 0, more = 1; more && round < 40; round++) {
        more = 0;
        for (int i = 0; i < rc.n; i++) {
            memset(&rc.fns[i].next, 0, sizeof(State));
            rc.fns[i].next.top = 1;
        }
        for (int i = 0; i < rc.n; i++)
            if (rc.fns[i].live)
                walk_fn(&rc, &rc.fns[i]);
        for (int i = 0; i < rc.n; i++) {
            RFn *f = &rc.fns[i];
            if (!f->live)
                continue;
            if (f->root || !f->called) {
                State none = {0};
                state_meet(&f->next, &none);
            }
            if (!state_eq(&f->entry, &f->next)) {
                f->entry = f->next;
                more = 1;
            }
        }
    }
    rc.record = 1;
    for (int i = 0; i < rc.n; i++)
        if (rc.fns[i].live)
            walk_fn(&rc, &rc.fns[i]);
    report_guarded(&rc);
    gather_touches(&rc);
    report_unlocked(&rc);
    show_warnings();
    cg->cur_pkg = saved_pkg;
    cg->tenv = NULL;
    diag_file = saved_file;
}
