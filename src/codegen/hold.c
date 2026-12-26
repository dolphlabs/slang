/* Holding a borrowed value while other code runs.
 *
 * A read of a place (h.name, xs[i], *r) hands out the pointer the place
 * holds and takes no reference of its own. That is safe only while the
 * place keeps it: in f(h, h.name), a body of f that stores a new h.name
 * frees the str its own second parameter still names. The same goes for
 * every value read before code that may store: the left operand of
 * h.name + g(h), the base of h.items[g(h)], the list a loop walks.
 *
 * So such a value is held: gen_expr retains it as it is read (Expr.hold)
 * and it counts as fresh from there (expr_is_rc_fresh), which makes the
 * code that already releases a temporary after its last use release this
 * one too. A `&` into an object that is itself only reached through another
 * (f(&h.inner.v)) holds that object (hold_owner).
 *
 * A reference costs a count each way, so it is taken only when what runs in
 * between may drop one: when it reaches a function that is not "quiet". A
 * quiet function stores no reference into anything it did not make, calls
 * only quiet functions, and waits for no other task (which could store on
 * its behalf). compute_quiet_fns finds them by name, before any body is
 * generated; what it cannot tell is taken to drop. */
#include "internal.h"

/* What evaluating something may do to a value read before it. */
#define EFF_DROP 1 /* release a reference held by an object in reach */
#define EFF_MUT 2  /* may store into a local of the caller: it is given a
                      &mut, or something holding one */

#define EFF_TARGET 4 /* changes the local HoldEnv.target names */
#define EFF_WATCH 8  /* assigns the local HoldEnv.watch names */

/* What a store to a place of this type does. */
enum { TC_SCALAR, TC_SCALAR_ELEMS, TC_RC };

typedef struct {
    int loud;    /* some function of this name may drop a reference */
    int mutself; /* some method of this name takes &mut self */
    int fn_field;   /* some struct field of this name holds a function */
    int field;      /* some struct has a field of this name ... */
    int field_tc;   /* ... and the worst class among their types */
} HoldName;

typedef struct {
    CG *cg;
    FuncDecl *fn;      /* the body being classified, or NULL: generating */
    const char *watch; /* a local: assigning it drops what it held */
    const char *target; /* a local: changing it reports EFF_TARGET ... */
    int parts;          /* ... and so does changing a field of it */
    int lent;           /* only giving it out as &mut does, no assignment */
} HoldEnv;

static HoldName *hold_name(CG *cg, const char *pkg, const char *name,
                           int make) {
    char buf[256];
    size_t np = strlen(pkg), nn = strcspn(name, "[");
    if (np + nn + 2 > sizeof buf)
        return NULL; /* unknown: taken to drop */
    memcpy(buf, pkg, np);
    buf[np] = '\x01';
    memcpy(buf + np + 1, name, nn);
    buf[np + nn + 1] = '\0';
    HoldName *h = (HoldName *)cg_cache_get(&cg->hold_map, buf);
    if (!h && make) {
        h = (HoldName *)xmalloc(sizeof *h);
        memset(h, 0, sizeof *h);
        cg_cache_put(&cg->hold_map, buf, h);
    }
    return h;
}

/* The class of a type as written, whichever package wrote it: a name is
 * scalar only if every type of that name is. */
static int type_class(CG *cg, const char *t) {
    if (!t)
        return TC_RC;
    if (is_int(t) || is_flt(t) || !strcmp(t, "bool") ||
        !strcmp(t, "until") || !strcmp(t, "rawptr"))
        return TC_SCALAR;
    if (!strcmp(t, "bytes"))
        return TC_SCALAR_ELEMS;
    if (is_arr(t))
        return type_class(cg, arr_elem(t)) == TC_SCALAR ? TC_SCALAR_ELEMS
                                                        : TC_RC;
    const char *dot = strrchr(t, '.');
    const char *n = dot ? dot + 1 : t;
    int plain = 0;
    for (int i = 0; i < cg->enums.count; i++) {
        if (strcmp(cg->enums.items[i].name, n))
            continue;
        if (cg->enums.items[i].has_payload)
            return TC_RC;
        plain = 1;
    }
    for (int i = 0; plain && i < cg->structs.count; i++)
        if (!strcmp(cg->structs.items[i]->name, n))
            plain = 0;
    return plain ? TC_SCALAR : TC_RC;
}

/* A value that is a number or a bool by its form alone. `+` joins strs
 * too, so it is one only if both sides are. */
static int scalar_form(Expr *e) {
    switch (e->kind) {
    case EX_INT:
        return !e->as.int_lit.enum_ty;
    case EX_FLOAT:
    case EX_BOOL:
        return 1;
    case EX_CAST:
        return is_int(e->as.cast.ty) || is_flt(e->as.cast.ty);
    case EX_UNARY:
        return !strcmp(e->as.unary.op, "-") || !strcmp(e->as.unary.op, "!");
    case EX_BINARY:
        if (!strcmp(e->as.binary.op, "??"))
            return 0;
        if (!strcmp(e->as.binary.op, "+"))
            return scalar_form(e->as.binary.lhs) &&
                   scalar_form(e->as.binary.rhs);
        return strcmp(e->as.binary.op, "-") != 0 ||
               scalar_form(e->as.binary.lhs) ||
               scalar_form(e->as.binary.rhs);
    default:
        return 0;
    }
}

/* EFF_TARGET if `place` is env's target, or a part of it when parts count. */
static int target_eff(HoldEnv *env, Expr *place) {
    if (!env->target)
        return 0;
    while (env->parts && place->kind == EX_FIELD)
        place = place->as.field.base;
    if (place->kind != EX_IDENT)
        return 0;
    const char *n = place->as.ident.name;
    size_t len = strlen(env->target);
    return !strncmp(n, env->target, len) &&
                   (!n[len] || (env->parts && n[len] == '.'))
               ? EFF_TARGET
               : 0;
}

static int expr_eff(HoldEnv *env, Expr *e);
static int block_eff(HoldEnv *env, Block *b);

static int exprs_eff(HoldEnv *env, Expr **es, int n) {
    int eff = 0;
    for (int i = 0; i < n; i++)
        eff |= expr_eff(env, es[i]);
    return eff;
}

static int block_declares(Block *b, const char *name);

static int stmt_declares(Stmt *s, const char *name) {
    switch (s->kind) {
    case ST_LET:
        return !strcmp(s->as.let.name, name);
    case ST_IF:
        return block_declares(s->as.if_stmt.then_blk, name) ||
               block_declares(s->as.if_stmt.else_blk, name);
    case ST_WHILE:
        return block_declares(s->as.while_stmt.body, name);
    case ST_FOR:
        return block_declares(s->as.for_stmt.body, name);
    case ST_FOR_IN:
        return !strcmp(s->as.for_in.name, name) ||
               (s->as.for_in.name2 && !strcmp(s->as.for_in.name2, name)) ||
               block_declares(s->as.for_in.body, name);
    case ST_GUARD_LET:
        return !strcmp(s->as.guard_let.name, name) ||
               block_declares(s->as.guard_let.body, name);
    case ST_UNSAFE:
        return block_declares(s->as.unsafe_blk.body, name);
    case ST_IF_LET:
        return !strcmp(s->as.if_let.name, name) ||
               block_declares(s->as.if_let.then_blk, name) ||
               block_declares(s->as.if_let.else_blk, name);
    case ST_SWITCH:
        for (int i = 0; i < s->as.switch_stmt.ncases; i++) {
            SwitchCase *c = &s->as.switch_stmt.cases[i];
            for (int j = 0; j < c->nbindings; j++)
                if (!strcmp(c->bindings[j], name))
                    return 1;
            if (block_declares(c->body, name))
                return 1;
        }
        return block_declares(s->as.switch_stmt.def, name);
    default:
        return 0;
    }
}

static int block_declares(Block *b, const char *name) {
    for (int i = 0; b && i < b->count; i++)
        if (stmt_declares(b->stmts[i], name))
            return 1;
    return 0;
}

static const char *param_type(FuncDecl *f, const char *name) {
    for (int i = 0; f && i < f->nparams; i++)
        if (!strcmp(f->params[i], name))
            return f->param_types[i];
    return NULL;
}

/* A name that may be a local: calling it calls a function value. */
static int is_local(HoldEnv *env, const char *name) {
    if (!env->fn)
        return var_find(env->cg, name) != NULL;
    return param_type(env->fn, name) || block_declares(env->fn->body, name);
}

/* What the callee of `e` (EX_CALL or EX_METHOD) may do, its arguments and
 * receiver aside. Resolved by name: a method call counts every method of
 * that name, whatever its receiver turns out to be. */
static int callee_eff(HoldEnv *env, Expr *e) {
    CG *cg = env->cg;
    const char *name = e->as.call.name;
    const char *method = NULL;
    int target = 0;
    if (e->kind == EX_METHOD) {
        method = e->as.method.name;
    } else if (!name) {
        return EFF_DROP;
    } else {
        char *left, *right;
        if (split_dotted(name, &left, &right)) {
            const char *pkg = import_try(cg, left);
            if (!pkg || is_local(env, left)) {
                method = right;
            } else {
                HoldName *f = hold_name(cg, pkg, right, 0);
                if (!f && is_native_pkg(cg, pkg))
                    return strcmp(pkg, "c") || strcmp(right, "drop")
                               ? 0 /* a runtime function runs no slang code */
                               : EFF_DROP;
                return !f || f->loud ? EFF_DROP : 0;
            }
        }
    }
    if (method) {
        HoldName *m = hold_name(cg, "", method, 0);
        if (m && m->mutself && env->target) {
            if (e->kind == EX_METHOD)
                target = target_eff(env, e->as.method.recv);
            else if (!strncmp(name, env->target, strlen(env->target)) &&
                     name[strlen(env->target)] == '.')
                target = EFF_TARGET;
        }
        int eff = !m || m->mutself ? EFF_MUT | target : 0;
        return !m || m->loud || m->fn_field ? eff | EFF_DROP : eff;
    }
    if (is_local(env, name))
        return EFF_DROP;
    if (is_builtin_name(name)) {
        /* These drop or hand out an element, or wait for another task,
           which may store before this one runs again. */
        static const char *const loud[] = {
            "del", "pop", "chan_send", "chan_recv", "chan_close",
            "mutex_lock", "mutex_unlock", "mutex_trylock", "join_wait", NULL,
        };
        for (int i = 0; loud[i]; i++)
            if (!strcmp(name, loud[i]))
                return EFF_DROP;
        return 0;
    }
    HoldName *f = hold_name(cg, cg->cur_pkg, name, 0);
    return !f || f->loud ? EFF_DROP : 0;
}

static int expr_eff(HoldEnv *env, Expr *e) {
    if (!e)
        return 0;
    switch (e->kind) {
    case EX_IDENT: {
        VarSym *v = env->fn ? NULL : var_find(env->cg, e->as.ident.name);
        if (v && (strstr(v->slang, "&mut") || strchr(v->slang, '\'')))
            return EFF_MUT;
        return 0;
    }
    case EX_BINARY:
        return expr_eff(env, e->as.binary.lhs) |
               expr_eff(env, e->as.binary.rhs);
    case EX_UNARY:
        return expr_eff(env, e->as.unary.operand) |
               (!strcmp(e->as.unary.op, "&mut")
                    ? EFF_MUT | target_eff(env, e->as.unary.operand)
                    : 0);
    case EX_CAST:
        return expr_eff(env, e->as.cast.operand);
    case EX_INDEX:
        return expr_eff(env, e->as.index.base) |
               expr_eff(env, e->as.index.index);
    case EX_SLICE:
        return expr_eff(env, e->as.slice.base) |
               expr_eff(env, e->as.slice.start) |
               expr_eff(env, e->as.slice.end);
    case EX_LIST:
        return exprs_eff(env, e->as.list.elems, e->as.list.nelems);
    case EX_MAPLIT:
        return exprs_eff(env, e->as.maplit.keys, e->as.maplit.npairs) |
               exprs_eff(env, e->as.maplit.vals, e->as.maplit.npairs);
    case EX_FIELD:
        return expr_eff(env, e->as.field.base);
    case EX_STRUCTLIT:
        return exprs_eff(env, e->as.structlit.vals, e->as.structlit.nfields);
    case EX_SPAWN:
        return EFF_DROP | EFF_MUT | expr_eff(env, e->as.spawn.call);
    case EX_SWITCH: {
        int eff = expr_eff(env, e->as.switch_expr.scrut) |
                  expr_eff(env, e->as.switch_expr.def);
        for (int i = 0; i < e->as.switch_expr.ncases; i++)
            eff |= expr_eff(env, e->as.switch_expr.cases[i].value);
        return eff;
    }
    case EX_CALL:
        return callee_eff(env, e) | expr_eff(env, e->as.call.callee) |
               exprs_eff(env, e->as.call.args, e->as.call.nargs);
    case EX_METHOD:
        return callee_eff(env, e) | expr_eff(env, e->as.method.recv) |
               exprs_eff(env, e->as.method.args, e->as.method.nargs);
    default:
        return 0;
    }
}

/* The type of what `e` reads, when its last name alone tells: a parameter
 * (`xs`, `*r`), or a field, over every struct with a field of that name. */
static int place_class(HoldEnv *env, Expr *e, int deref) {
    const char *name = NULL, *field = NULL;
    if (e->kind == EX_IDENT) {
        const char *dot = strchr(e->as.ident.name, '.');
        if (dot)
            field = dot + 1;
        else
            name = e->as.ident.name;
    } else if (e->kind == EX_FIELD) {
        field = e->as.field.name;
    }
    if (field) {
        HoldName *h = deref ? NULL : hold_name(env->cg, "", field, 0);
        return h && h->field ? h->field_tc : TC_RC;
    }
    if (!name)
        return TC_RC;
    const char *t = NULL;
    if (env->fn) {
        if (!block_declares(env->fn->body, name))
            t = param_type(env->fn, name);
    } else {
        VarSym *v = var_find(env->cg, name);
        t = v ? v->slang : NULL;
    }
    if (t && deref) {
        if (strncmp(t, "&mut ", 5))
            return TC_RC;
        t += 5;
    }
    return type_class(env->cg, t);
}

static int assign_eff(HoldEnv *env, Stmt *s) {
    Expr *t = s->as.assign.target, *v = s->as.assign.value;
    int eff = expr_eff(env, v) | (env->lent ? 0 : target_eff(env, t));
    switch (t->kind) {
    case EX_IDENT: {
        const char *n = t->as.ident.name;
        size_t root = strcspn(n, ".");
        if (env->watch && strlen(env->watch) == root &&
            !strncmp(env->watch, n, root))
            eff |= EFF_WATCH;
        /* a whole local: its old value was its own reference */
        if (n[root] && place_class(env, t, 0) != TC_SCALAR)
            eff |= EFF_DROP;
        return eff;
    }
    case EX_FIELD:
        eff |= expr_eff(env, t->as.field.base);
        return place_class(env, t, 0) == TC_SCALAR ? eff : eff | EFF_DROP;
    case EX_INDEX:
        eff |= expr_eff(env, t->as.index.base) |
               expr_eff(env, t->as.index.index);
        if (scalar_form(v) ||
            place_class(env, t->as.index.base, 0) == TC_SCALAR_ELEMS)
            return eff;
        return eff | EFF_DROP;
    case EX_UNARY:
        eff |= expr_eff(env, t->as.unary.operand);
        if (scalar_form(v) ||
            place_class(env, t->as.unary.operand, 1) == TC_SCALAR)
            return eff;
        return eff | EFF_DROP;
    default:
        return eff | EFF_DROP;
    }
}

static int stmt_eff(HoldEnv *env, Stmt *s) {
    switch (s->kind) {
    case ST_LET:
        return expr_eff(env, s->as.let.init);
    case ST_ASSIGN:
        return assign_eff(env, s);
    case ST_IF:
        return expr_eff(env, s->as.if_stmt.cond) |
               block_eff(env, s->as.if_stmt.then_blk) |
               block_eff(env, s->as.if_stmt.else_blk);
    case ST_WHILE:
        return expr_eff(env, s->as.while_stmt.cond) |
               block_eff(env, s->as.while_stmt.body);
    case ST_FOR:
        return expr_eff(env, s->as.for_stmt.start) |
               expr_eff(env, s->as.for_stmt.end) |
               block_eff(env, s->as.for_stmt.body);
    case ST_FOR_IN:
        return expr_eff(env, s->as.for_in.iter) |
               block_eff(env, s->as.for_in.body);
    case ST_RETURN:
        return expr_eff(env, s->as.ret.value);
    case ST_BREAK:
    case ST_CONTINUE:
        return 0;
    case ST_EXPR: {
        Expr *e = s->as.expr_stmt.expr;
        return expr_eff(env, e);
    }
    case ST_GUARD_LET:
        return expr_eff(env, s->as.guard_let.expr) |
               expr_eff(env, s->as.guard_let.err_expr) |
               block_eff(env, s->as.guard_let.body);
    case ST_IF_LET:
        return expr_eff(env, s->as.if_let.expr) |
               expr_eff(env, s->as.if_let.err_expr) |
               block_eff(env, s->as.if_let.then_blk) |
               block_eff(env, s->as.if_let.else_blk);
    case ST_DEFER:
        return expr_eff(env, s->as.defer_stmt.call);
    case ST_UNSAFE:
        return block_eff(env, s->as.unsafe_blk.body);
    case ST_SWITCH: {
        int eff = expr_eff(env, s->as.switch_stmt.scrut) |
                  block_eff(env, s->as.switch_stmt.def);
        for (int i = 0; i < s->as.switch_stmt.ncases; i++)
            eff |= block_eff(env, s->as.switch_stmt.cases[i].body);
        return eff;
    }
    case ST_SPAWN:
        return EFF_DROP | EFF_MUT | expr_eff(env, s->as.spawn.call);
    case ST_SELECT: {
        /* waits for another task */
        int eff = EFF_DROP | EFF_MUT | block_eff(env, s->as.select_stmt.def);
        for (int i = 0; i < s->as.select_stmt.ncases; i++) {
            SelectCase *c = &s->as.select_stmt.cases[i];
            eff |= expr_eff(env, c->ch) | expr_eff(env, c->val) |
                   expr_eff(env, c->guard) | block_eff(env, c->body);
        }
        return eff;
    }
    default:
        return EFF_DROP | EFF_MUT;
    }
}

static int block_eff(HoldEnv *env, Block *b) {
    int eff = 0;
    for (int i = 0; b && i < b->count; i++)
        eff |= stmt_eff(env, b->stmts[i]);
    return eff;
}

/* ---- Which functions are quiet -------------------------------------------- */

/* An owned parameter is dropped by the function given it. */
static int param_dropped(const char *t) {
    return !strncmp(t, "own ", 4) || type_is_arena(t) || type_is_link(t) ||
           type_is_trip(t);
}

/* Declare `f` under its name: its package's for a function, the one shared
 * name for a method. */
static HoldName *declare_fn(CG *cg, FuncDecl *f, int method) {
    HoldName *h = hold_name(cg, method ? "" : cg->cur_pkg, f->name, 1);
    if (!h)
        return NULL;
    if (!f->body)
        h->loud = 1; /* extern: C code, which may call back */
    for (int i = 0; i < f->nparams; i++)
        if (param_dropped(f->param_types[i]))
            h->loud = 1;
    if (method && f->nparams && !strncmp(f->param_types[0], "&mut", 4))
        h->mutself = 1;
    return h;
}

static int classify_fn(CG *cg, FuncDecl *f, int method) {
    HoldName *h = hold_name(cg, method ? "" : cg->cur_pkg, f->name, 0);
    if (!h || h->loud || !f->body)
        return 0;
    HoldEnv env = { .cg = cg, .fn = f };
    if (!(block_eff(&env, f->body) & EFF_DROP))
        return 0;
    h->loud = 1;
    return 1;
}

void compute_quiet_fns(CG *cg, Package *pkgs, int npkgs) {
    const char *saved = cg->cur_pkg;
    /* round 0 declares every name; the rest mark functions that drop until
       none is added, so a recursive one is quiet unless something in it
       is not */
    int changed = 1;
    for (int round = 0; changed; round++) {
        changed = round == 0;
        for (int i = 0; i < npkgs; i++) {
            cg->cur_pkg = pkgs[i].name;
            Program *prog = pkgs[i].prog;
            if (!prog)
                continue;
            for (int j = 0; j < prog->nfuncs; j++) {
                if (!round)
                    declare_fn(cg, prog->funcs[j], 0);
                else
                    changed |= classify_fn(cg, prog->funcs[j], 0);
            }
            Block *top = prog->main_body;
            for (int j = 0; top && j < top->count; j++) {
                Stmt *st = top->stmts[j];
                if (st->kind == ST_STRUCT && !round) {
                    for (int q = 0; q < st->as.struct_decl.nfields; q++) {
                        const char *t = st->as.struct_decl.ftypes[q];
                        HoldName *h = hold_name(
                            cg, "", st->as.struct_decl.fields[q], 1);
                        if (!h)
                            continue;
                        int tc = type_class(cg, t);
                        if (tc > h->field_tc)
                            h->field_tc = tc;
                        h->field = 1;
                        h->fn_field |= is_fn(t);
                    }
                }
                if (st->kind != ST_IMPL)
                    continue;
                for (int q = 0; q < st->as.impl.nfuncs; q++) {
                    if (!round)
                        declare_fn(cg, st->as.impl.funcs[q], 1);
                    else
                        changed |= classify_fn(cg, st->as.impl.funcs[q], 1);
                }
            }
        }
    }
    cg->cur_pkg = saved;
}

/* ---- Holding, while generating -------------------------------------------- */

int hold_expr_eff(CG *cg, Expr *e) {
    HoldEnv env = { .cg = cg };
    return expr_eff(&env, e);
}

int hold_exprs_eff(CG *cg, Expr **es, int n) {
    HoldEnv env = { .cg = cg };
    return exprs_eff(&env, es, n);
}

int hold_callee_eff(CG *cg, Expr *call) {
    HoldEnv env = { .cg = cg };
    return callee_eff(&env, call);
}

/* A type whose value is a pointer to where its fields are. */
static int is_pointer_type(CG *cg, const char *t) {
    char *inner;
    TypeWrap w = type_wrap(t, &inner);
    return w != TW_NONE || struct_type_is_gc(cg, t);
}

/* How the value `e` reads is kept alive: PL_NONE, by nothing that a store
 * could take away (not a place, or a borrow the caller holds); PL_LOCAL, by
 * a local's own reference (*root names it), which only a store to that
 * local, or through a &mut to it, drops; PL_REACHED, by an object other
 * code may reach too. */
enum { PL_NONE, PL_LOCAL, PL_REACHED };

static int name_place(CG *cg, const char *name, int line, const char **root) {
    VarSym *v = var_find(cg, name);
    char *left, *right;
    if (v) {
        if (v->stack || (v->rc_owned != 1 && v->rc_owned != 4))
            return PL_NONE;
        *root = v->name;
        return PL_LOCAL;
    }
    if (!split_dotted(name, &left, &right) || import_try(cg, left))
        return PL_NONE;
    if (is_pointer_type(cg, infer_ident_name(cg, left, line)))
        return PL_REACHED;
    return name_place(cg, left, line, root);
}

static int place_of(CG *cg, Expr *e, const char **root) {
    *root = NULL;
    while (e && !e->c_tmp && !e->hold) {
        switch (e->kind) {
        case EX_IDENT:
            return name_place(cg, e->as.ident.name, e->line, root);
        case EX_FIELD:
            if (is_pointer_type(cg, infer_type(cg, e->as.field.base)))
                return expr_is_rc_fresh(cg, e) ? PL_NONE : PL_REACHED;
            e = e->as.field.base;
            break;
        case EX_INDEX:
            return expr_is_rc_fresh(cg, e) ? PL_NONE : PL_REACHED;
        case EX_UNARY:
            return !strcmp(e->as.unary.op, "*") ? PL_REACHED : PL_NONE;
        default:
            return PL_NONE;
        }
    }
    return PL_NONE;
}

/* Is `root`, a local, given out as `&mut` anywhere in the function being
 * generated? If not, no code but the function's own can store into it. */
static int local_lent(CG *cg, const char *root) {
    HoldEnv env = { .cg = cg, .target = root, .parts = 1, .lent = 1 };
    return !cg->fn_body || (block_eff(&env, cg->fn_body) & EFF_TARGET);
}

static int place_dropped(CG *cg, int place, const char *root, int eff) {
    if (place == PL_REACHED)
        return (eff & EFF_DROP) != 0;
    if (place != PL_LOCAL)
        return 0;
    return (eff & EFF_WATCH) || ((eff & EFF_DROP) && (eff & EFF_MUT) &&
                                 local_lent(cg, root));
}

/* Must the value `e` reads be held while something with effects `eff` runs? */
int hold_needed(CG *cg, Expr *e, int eff) {
    const char *root;
    if (!(eff & (EFF_DROP | EFF_WATCH)) || !e || e->hold || e->c_tmp)
        return 0;
    int place = place_of(cg, e, &root);
    if (!place_dropped(cg, place, root, eff))
        return 0;
    const char *t = infer_type(cg, e);
    return type_is_rc_managed(cg, t) || type_is_rc_value(cg, t);
}

/* Mark `e` to be read with a reference of its own if `eff` calls for it:
 * from here on it is fresh, and whoever reads it releases it. */
void hold_expr(CG *cg, Expr *e, int eff) {
    if (hold_needed(cg, e, eff))
        e->hold = 1;
}

/* Mark each of `es` for what the ones after it do, then `tail`. */
void hold_exprs(CG *cg, Expr **es, int n, int tail) {
    int eff = tail;
    for (int i = n - 1; i >= 0; i--) {
        hold_expr(cg, es[i], eff);
        eff |= hold_expr_eff(cg, es[i]);
    }
}

/* The base of xs[f()] or xs[a()..b()], or the list of push(xs, f()). */
int hold_base_needed(CG *cg, Expr *e) {
    if (e->kind == EX_INDEX)
        return hold_needed(cg, e->as.index.base,
                           hold_expr_eff(cg, e->as.index.index));
    if (e->kind == EX_SLICE)
        return hold_needed(cg, e->as.slice.base,
                           hold_expr_eff(cg, e->as.slice.start) |
                               hold_expr_eff(cg, e->as.slice.end));
    if (e->kind == EX_CALL && e->as.call.name &&
        !strcmp(e->as.call.name, "push") && e->as.call.nargs == 2)
        return hold_needed(cg, e->as.call.args[0],
                           hold_expr_eff(cg, e->as.call.args[1]));
    return 0;
}

/* Mark `e`, which a loop or a switch reads on through `bodies`. */
void hold_over_blocks(CG *cg, Expr *e, Block **bodies, int n) {
    const char *root;
    int place = place_of(cg, e, &root);
    if (place == PL_NONE)
        return;
    HoldEnv env = { .cg = cg, .watch = place == PL_LOCAL ? root : NULL };
    int eff = 0;
    for (int i = 0; i < n; i++)
        eff |= block_eff(&env, bodies[i]);
    hold_expr(cg, e, eff);
}

/* Bind the RC value `e` reads to a C temp in `pre`, holding a reference
 * `post` releases, if `eff` calls for it. Returns `e`, now read from that
 * temp (its c_tmp is set, for the caller to clear), or NULL. */
Expr *hold_value(CG *cg, Expr *e, int eff, StrBuf *pre, StrBuf *post,
                 int *uw_first) {
    if (!hold_needed(cg, e, eff))
        return NULL;
    const char *t = infer_type(cg, e);
    char *name = xasprintf("_sl_ho%d", cg->tmp_id++);
    sb_append(pre, xasprintf("%s %s = %s; %s", ctype_of(cg, t), name,
                             gen_expr(cg, e), rc_store_retain(cg, t, name, 0)));
    sb_append(post, rc_store_release_old(cg, t, name));
    int k = uw_tmp_open(cg, pre, name, t);
    if (k >= 0 && *uw_first < 0)
        *uw_first = k;
    e->c_tmp = name;
    return e;
}

/* A place naming an object, given as `&T` with T the object's type: the
 * callee reads the object through it all along, so it gets a reference to a
 * temp holding the object, not to the place, which could be stored to
 * meanwhile. Returns what hold_value does. */
Expr *hold_lent(CG *cg, Expr *place, const char *pt, int eff, StrBuf *pre,
                StrBuf *post, int *uw_first) {
    char *in;
    const char *root;
    if (type_wrap(pt, &in) != TW_REF || !struct_type_is_gc(cg, in) ||
        place_of(cg, place, &root) != PL_REACHED ||
        type_wrap(infer_type(cg, place), &in) != TW_NONE)
        return NULL;
    return hold_value(cg, place, eff, pre, post, uw_first);
}

/* `&place`, or a method's receiver borrowed in place: hold the object the
 * place is inside, as hold_value does. */
Expr *hold_owner(CG *cg, Expr *place, int eff, StrBuf *pre, StrBuf *post,
                 int *uw_first) {
    if (!(eff & EFF_DROP))
        return NULL;
    Expr *cur = place, *owner = NULL;
    Expr *left_name = NULL;
    while (cur && !owner) {
        if (cur->c_tmp)
            return NULL;
        if (cur->kind == EX_FIELD) {
            if (is_pointer_type(cg, infer_type(cg, cur->as.field.base)))
                owner = cur->as.field.base;
            else
                cur = cur->as.field.base;
        } else if (cur->kind == EX_IDENT) {
            char *left, *right;
            if (var_find(cg, cur->as.ident.name) ||
                !split_dotted(cur->as.ident.name, &left, &right) ||
                import_try(cg, left) ||
                !is_pointer_type(cg, infer_ident_name(cg, left, cur->line)))
                return NULL;
            left_name = (Expr *)xmalloc(sizeof *left_name);
            memset(left_name, 0, sizeof *left_name);
            left_name->kind = EX_IDENT;
            left_name->line = cur->line;
            left_name->as.ident.name = left;
            owner = left_name;
        } else {
            return NULL;
        }
    }
    /* a reference to a gc struct: what it points at holds the object */
    char *in;
    if (owner->kind == EX_IDENT &&
        type_wrap(infer_type(cg, owner), &in) != TW_NONE &&
        struct_type_is_gc(cg, in)) {
        left_name = (Expr *)xmalloc(sizeof *left_name);
        memset(left_name, 0, sizeof *left_name);
        left_name->kind = EX_UNARY;
        left_name->line = owner->line;
        left_name->as.unary.op = xstrdup("*");
        left_name->as.unary.operand = owner;
        owner = left_name;
    }
    Expr *held = hold_value(cg, owner, eff, pre, post, uw_first);
    return left_name ? NULL : held;
}

/* A store into an object reached through another (h.items[i] = f(h)): the
 * container is read before the value is computed, so it is held for the
 * statement, as a hidden owned local of a C block opened here. Returns the
 * node now read from it, or NULL; the caller clears the node's c_tmp, drops
 * the local and closes the block. */
Expr *hold_store_base(CG *cg, Stmt *s) {
    Expr *t = s->as.assign.target;
    int eff = hold_expr_eff(cg, s->as.assign.value);
    Expr *base = NULL;
    if (t->kind == EX_FIELD) {
        /* the pointer nearest the slot, past structs held by value */
        base = t->as.field.base;
        while (base->kind == EX_FIELD &&
               !is_pointer_type(cg, infer_type(cg, base)))
            base = base->as.field.base;
        if (base->kind == EX_INDEX &&
            !is_pointer_type(cg, infer_type(cg, base)))
            t = base; /* xs[i].f = v on a list or map of value structs */
    }
    if (t->kind == EX_INDEX) {
        eff |= hold_expr_eff(cg, t->as.index.index);
        base = t->as.index.base;
    }
    if (!base || base->c_tmp)
        return NULL;
    const char *bt = infer_type(cg, base);
    /* a temporary (f()[0].x = v) is this statement's to release */
    int tmp = rc_is_tmp(cg, base, bt) && type_is_rc_managed(cg, bt);
    if (!tmp && !hold_needed(cg, base, eff))
        return NULL;
    char *name = xasprintf("_sl_hb%d", cg->tmp_id++);
    emit_line(cg, "{");
    cg->indent++;
    emit_line(cg, "%s %s = %s; %s", ctype_of(cg, bt), name, gen_expr(cg, base),
              rc_store_retain(cg, bt, name, tmp));
    var_push(cg, name, bt);
    VarSym *v = &cg->vars.items[cg->vars.count - 1];
    v->rc_owned = 1;
    uw_register(cg, v);
    base->c_tmp = name;
    return base;
}

int hold_block_drops(CG *cg, Block *b) {
    HoldEnv env = { .cg = cg };
    return (block_eff(&env, b) & EFF_DROP) != 0;
}

/* Is `name`, a parameter, loop variable or switch binding of type `t`,
 * changed in `b` or `e`: assigned, given out as `&mut`, or, a struct held by value,
 * in one of its fields? It borrows its value from the caller, the container
 * or the scrutinee, so the first change would release a reference that is
 * theirs: such a name takes its own when it is bound, and is an owned local
 * from then on. A shadowing `let` only makes this answer yes too often,
 * which costs one retain and release, never a wrong count. */
int hold_binding_changed(CG *cg, const char *name, const char *t, Block *b,
                         Expr *e) {
    char *inner;
    if (type_wrap(t, &inner) != TW_NONE ||
        (!type_is_rc_managed(cg, t) && !type_is_rc_value(cg, t)))
        return 0;
    HoldEnv env = { .cg = cg, .target = name,
                    .parts = !type_is_rc_managed(cg, t) };
    return ((block_eff(&env, b) | expr_eff(&env, e)) & EFF_TARGET) != 0;
}
