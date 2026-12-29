#include "internal.h"
#include "../diag.h"

#include <string.h>

typedef struct {
    DeferInfo *info;
    int id;
    int line;
    char *cal;
    char *recv;
    char **args;
    int nargs;
} MirDefer;

typedef struct {
    int cont;
    int brk;
    int is_loop; /* 1 = loop (break+continue target), 0 = switch (break only) */
    int base_n;  /* defer stack depth at switch arm entry */
    MirDefer *break_defers;
    int nbreak_defers;
} LoopFrame;

typedef struct {
    CG *cg;
    MirFn *fn;
    int cur;
    int tmp;
    LoopFrame *loops;
    int nloops;
    int loopcap;
    int loop_depth;
    int block_depth;
    int scope;
    int next_defer_id;
    MirDefer *defers;
    int ndefers;
    int defer_cap;
} Lower;

/* Names declared from here to scope_close are gone after it. */
static void scope_open(Lower *L) {
    MirFn *fn = L->fn;
    fn->scopes = (int *)xrealloc(fn->scopes,
                                 (size_t)(fn->nscopes + 1) * sizeof(int));
    fn->scopes[fn->nscopes] = L->scope;
    L->scope = fn->nscopes++;
}

static void scope_close(Lower *L) { L->scope = L->fn->scopes[L->scope]; }

static void block_in(Lower *L) {
    L->block_depth++;
    scope_open(L);
}

static void block_out(Lower *L) {
    L->block_depth--;
    scope_close(L);
}

static MirPlace *pl_local(const char *name) {
    MirPlace *p = (MirPlace *)xmalloc(sizeof(MirPlace));
    memset(p, 0, sizeof(MirPlace));
    p->kind = MP_LOCAL;
    p->as.local = xstrdup(name);
    return p;
}

static MirPlace *pl_field(MirPlace *base, const char *field) {
    MirPlace *p = (MirPlace *)xmalloc(sizeof(MirPlace));
    memset(p, 0, sizeof(MirPlace));
    p->kind = MP_FIELD;
    p->as.field.base = base;
    p->as.field.field = xstrdup(field);
    return p;
}

static MirPlace *pl_deref(MirPlace *base) {
    MirPlace *p = (MirPlace *)xmalloc(sizeof(MirPlace));
    memset(p, 0, sizeof(MirPlace));
    p->kind = MP_DEREF;
    p->as.deref = base;
    return p;
}

static MirPlace *pl_index(MirPlace *base, Expr *index) {
    MirPlace *p = (MirPlace *)xmalloc(sizeof(MirPlace));
    memset(p, 0, sizeof(MirPlace));
    p->kind = MP_INDEX;
    p->as.index.base = base;
    p->as.index.index = index;
    return p;
}

static MirRvalue *rv_use(MirPlace *pl, int line) {
    MirRvalue *r = (MirRvalue *)xmalloc(sizeof(MirRvalue));
    memset(r, 0, sizeof(MirRvalue));
    r->kind = MR_USE;
    r->place = pl;
    r->line = line;
    return r;
}

static MirRvalue *rv_ref(MirPlace *pl, int mut, int line) {
    MirRvalue *r = (MirRvalue *)xmalloc(sizeof(MirRvalue));
    memset(r, 0, sizeof(MirRvalue));
    r->kind = mut ? MR_REFMUT : MR_REF;
    r->place = pl;
    r->line = line;
    return r;
}

static MirRvalue *rv_expr(Expr *e) {
    MirRvalue *r = (MirRvalue *)xmalloc(sizeof(MirRvalue));
    memset(r, 0, sizeof(MirRvalue));
    r->kind = MR_EXPR;
    r->expr = e;
    r->line = e->line;
    return r;
}

static Expr *ex_new(ExprKind kind, int line) {
    Expr *e = (Expr *)xmalloc(sizeof(Expr));
    memset(e, 0, sizeof(Expr));
    e->kind = kind;
    e->line = line;
    return e;
}

static Expr *ex_ident(const char *name, int line) {
    Expr *e = ex_new(EX_IDENT, line);
    e->as.ident.name = xstrdup(name);
    return e;
}

static Expr *ex_bin(const char *op, Expr *l, Expr *r, int line) {
    Expr *e = ex_new(EX_BINARY, line);
    e->as.binary.op = xstrdup(op);
    e->as.binary.lhs = l;
    e->as.binary.rhs = r;
    return e;
}

static int new_bb(Lower *L) {
    MirFn *fn = L->fn;
    if (fn->nblocks == fn->bcap) {
        fn->bcap = fn->bcap ? fn->bcap * 2 : 8;
        fn->blocks = (MirBlock *)xrealloc(fn->blocks,
                                          (size_t)fn->bcap * sizeof(MirBlock));
    }
    memset(&fn->blocks[fn->nblocks], 0, sizeof(MirBlock));
    fn->blocks[fn->nblocks].term.kind = MT_NONE;
    return fn->nblocks++;
}

static int sealed(Lower *L) {
    return L->fn->blocks[L->cur].term.kind != MT_NONE;
}

static void set_term(Lower *L, MirTerm t) {
    if (sealed(L))
        return;
    t.scope = L->scope;
    L->fn->blocks[L->cur].term = t;
}

static void emit_goto(Lower *L, int target, int line) {
    MirTerm t;
    memset(&t, 0, sizeof(t));
    t.kind = MT_GOTO;
    t.line = line;
    t.target = target;
    set_term(L, t);
}

static void emit_if(Lower *L, MirPlace *cond, int then_bb, int else_bb,
                    int line) {
    MirTerm t;
    memset(&t, 0, sizeof(t));
    t.kind = MT_IF;
    t.line = line;
    t.cond = cond;
    t.then_bb = then_bb;
    t.else_bb = else_bb;
    set_term(L, t);
}

static void push_stmt(Lower *L, MirStmt *s) {
    if (sealed(L))
        return;
    s->scope = L->scope;
    s->file = diag_file;
    MirBlock *b = &L->fn->blocks[L->cur];
    if (b->nstmts == b->cap) {
        b->cap = b->cap ? b->cap * 2 : 8;
        b->stmts = (MirStmt **)xrealloc(b->stmts,
                                        (size_t)b->cap * sizeof(MirStmt *));
    }
    b->stmts[b->nstmts++] = s;
}

static void add_local(Lower *L, const char *name, const char *ty) {
    MirFn *fn = L->fn;
    if (fn->nlocals == fn->lcap) {
        fn->lcap = fn->lcap ? fn->lcap * 2 : 8;
        fn->locals = (MirLocal *)xrealloc(fn->locals,
                                          (size_t)fn->lcap * sizeof(MirLocal));
    }
    fn->locals[fn->nlocals].name = xstrdup(name);
    fn->locals[fn->nlocals].ty = ty;
    fn->locals[fn->nlocals].inner_scope = (L->block_depth > 0);
    fn->locals[fn->nlocals].scope = L->scope;
    fn->nlocals++;
}

static char *fresh(Lower *L, const char *ty) {
    char *n = xasprintf("_t%d", L->tmp++);
    add_local(L, n, ty);
    return n;
}

static void push_loop(Lower *L, int cont, int brk) {
    if (L->nloops == L->loopcap) {
        L->loopcap = L->loopcap ? L->loopcap * 2 : 4;
        L->loops = (LoopFrame *)xrealloc(L->loops,
                                         (size_t)L->loopcap * sizeof(LoopFrame));
    }
    memset(&L->loops[L->nloops], 0, sizeof(LoopFrame));
    L->loops[L->nloops].cont = cont;
    L->loops[L->nloops].brk = brk;
    L->loops[L->nloops].is_loop = 1;
    L->nloops++;
}

/* A `switch` arm block: `break` targets the switch join, `continue`
 * still targets the enclosing loop. */
static void push_switch(Lower *L, int join, int base_n) {
    if (L->nloops == L->loopcap) {
        L->loopcap = L->loopcap ? L->loopcap * 2 : 4;
        L->loops = (LoopFrame *)xrealloc(L->loops,
                                         (size_t)L->loopcap * sizeof(LoopFrame));
    }
    memset(&L->loops[L->nloops], 0, sizeof(LoopFrame));
    L->loops[L->nloops].cont = -1;
    L->loops[L->nloops].brk = join;
    L->loops[L->nloops].is_loop = 0;
    L->loops[L->nloops].base_n = base_n;
    L->nloops++;
}

static void pop_loop(Lower *L) { L->nloops--; }

static MirRvalue *lower_switch_value(Lower *L, Expr *e);

MirPlace *mir_as_place(CG *cg, Expr *e) {
    if (!e)
        return NULL;
    switch (e->kind) {
    case EX_IDENT: {
        char *left, *right;
        if (split_dotted(e->as.ident.name, &left, &right) &&
            !import_try(cg, left))
            return pl_field(pl_local(left), right);
        return pl_local(e->as.ident.name);
    }
    case EX_FIELD: {
        MirPlace *b = mir_as_place(cg, e->as.field.base);
        return b ? pl_field(b, e->as.field.name) : NULL;
    }
    case EX_UNARY:
        if (!strcmp(e->as.unary.op, "*")) {
            MirPlace *b = mir_as_place(cg, e->as.unary.operand);
            return b ? pl_deref(b) : NULL;
        }
        return NULL;
    case EX_INDEX: {
        MirPlace *b = mir_as_place(cg, e->as.index.base);
        return b ? pl_index(b, e->as.index.index) : NULL;
    }
    default:
        return NULL;
    }
}

static MirRvalue *lower_rvalue(Lower *L, Expr *e) {
    if (e->kind == EX_UNARY &&
        (!strcmp(e->as.unary.op, "&") || !strcmp(e->as.unary.op, "&mut"))) {
        MirPlace *pl = mir_as_place(L->cg, e->as.unary.operand);
        if (pl)
            return rv_ref(pl, !strcmp(e->as.unary.op, "&mut"), e->line);
    }
    if (e->kind == EX_SWITCH)
        return lower_switch_value(L, e);
    MirPlace *pl = mir_as_place(L->cg, e);
    if (pl)
        return rv_use(pl, e->line);
    return rv_expr(e);
}

static void emit_assign(Lower *L, MirPlace *dest, MirRvalue *src, int line) {
    MirStmt *s = (MirStmt *)xmalloc(sizeof(MirStmt));
    memset(s, 0, sizeof(MirStmt));
    s->kind = MS_ASSIGN;
    s->line = line;
    s->dest = dest;
    s->src = src;
    push_stmt(L, s);
}

static void emit_eval(Lower *L, MirRvalue *src, int line) {
    MirStmt *s = (MirStmt *)xmalloc(sizeof(MirStmt));
    memset(s, 0, sizeof(MirStmt));
    s->kind = MS_EVAL;
    s->line = line;
    s->src = src;
    push_stmt(L, s);
}

static MirPlace *lower_cond(Lower *L, Expr *e) {
    MirRvalue *rv = lower_rvalue(L, e);
    if (rv->kind == MR_USE && rv->place->kind == MP_LOCAL)
        return rv->place;
    char *t = fresh(L, "bool");
    emit_assign(L, pl_local(t), rv, e->line);
    return pl_local(t);
}

static const char *let_ty(Lower *L, Stmt *s) {
    const char *ann = s->as.let.type_ann;
    if (ann)
        ann = canon_type(L->cg, ann, s->line);
    Expr *init = s->as.let.init;
    if (init->kind == EX_LIST && init->as.list.nelems == 0)
        return ann;
    if (init->kind == EX_MAPLIT && init->as.maplit.npairs == 0)
        return ann;
    const char *saved = expect_push(L->cg, ann);
    const char *it = infer_type(L->cg, init);
    L->cg->expect = saved;
    return ann ? ann : it;
}


static void mir_push_defer(Lower *L, MirDefer md) {
    if (L->ndefers == L->defer_cap) {
        L->defer_cap = L->defer_cap ? L->defer_cap * 2 : 8;
        L->defers = (MirDefer *)xrealloc(L->defers,
                                         (size_t)L->defer_cap * sizeof(MirDefer));
    }
    L->defers[L->ndefers++] = md;
}

static void mir_add_defer_slot(Lower *L, const char *name, const char *ty) {
    add_local(L, name, ty);
    L->fn->locals[L->fn->nlocals - 1].inner_scope = 0;
    L->fn->locals[L->fn->nlocals - 1].scope = 0;
    var_push(L->cg, name, ty);
}

static int reaches_join(Lower *L, int join) {
    if (!sealed(L))
        return 1;
    MirTerm *t = &L->fn->blocks[L->cur].term;
    return t->kind == MT_GOTO && t->target == join;
}

static void kept_push_defer_unique(MirDefer **kept, int *nkept, MirDefer md) {
    for (int i = 0; i < *nkept; i++) {
        if ((*kept)[i].id == md.id)
            return;
    }
    *kept = (MirDefer *)xrealloc(*kept, (size_t)(*nkept + 1) * sizeof(MirDefer));
    (*kept)[(*nkept)++] = md;
}

static void mir_collect_branch_defers(Lower *L, int join, int base_n,
                                      MirDefer **kept, int *nkept) {
    if (reaches_join(L, join)) {
        for (int k = base_n; k < L->ndefers; k++)
            kept_push_defer_unique(kept, nkept, L->defers[k]);
    }
}

static void emit_defers_exit_mir(Lower *L, int line) {
    for (int k = L->ndefers - 1; k >= 0; k--) {
        MirDefer *md = &L->defers[k];
        DeferInfo *d = md->info;
        int eline = line ? line : md->line;
        if (d->is_print) {
            if (md->nargs > 0)
                emit_eval(L, rv_use(pl_local(md->args[0]), eline), eline);
            continue;
        }
        Expr *syn = ex_new(d->is_method_expr ? EX_METHOD : EX_CALL, eline);
        Expr *orig = d->stmt->as.defer_stmt.call;
        if (d->is_method_expr) {
            syn->as.method.recv = ex_ident(md->recv, eline);
            syn->as.method.name = xstrdup(d->method_name);
            syn->as.method.nargs = md->nargs;
            if (md->nargs > 0) {
                syn->as.method.args =
                    (Expr **)xmalloc((size_t)md->nargs * sizeof(Expr *));
                for (int i = 0; i < md->nargs; i++)
                    syn->as.method.args[i] = ex_ident(md->args[i], eline);
            }
        } else {
            if (md->cal) {
                syn->as.call.name = xstrdup("<function value>");
                syn->as.call.callee = ex_ident(md->cal, eline);
            } else if (md->recv) {
                syn->as.call.name = xasprintf("%s.%s", md->recv, d->method_name);
            } else {
                syn->as.call.name = xstrdup(d->callee_name);
                syn->as.call.enum_ty = orig->as.call.enum_ty
                                           ? xstrdup(orig->as.call.enum_ty)
                                           : NULL;
                syn->as.call.gsig = orig->as.call.gsig;
            }
            syn->as.call.nargs = md->nargs;
            if (md->nargs > 0) {
                syn->as.call.args =
                    (Expr **)xmalloc((size_t)md->nargs * sizeof(Expr *));
                for (int i = 0; i < md->nargs; i++) {
                    if (i == 0 && d->is_send_static)
                        syn->as.call.args[i] = orig->as.call.args[0];
                    else
                        syn->as.call.args[i] = ex_ident(md->args[i], eline);
                }
            }
        }
        emit_eval(L, rv_expr(syn), eline);
    }
}

static void lower_stmts(Lower *L, Stmt **stmts, int count);
static void lower_block(Lower *L, Block *b);

static void lower_stmt(Lower *L, Stmt *s) {
    if (s->file)
        diag_file = s->file;
    if (sealed(L))
        return;
    switch (s->kind) {
    case ST_LET: {
        const char *t = let_ty(L, s);
        add_local(L, s->as.let.name, t);
        var_redecl_check(L->cg, s->as.let.name, s->line);
        var_push(L->cg, s->as.let.name, t);
        emit_assign(L, pl_local(s->as.let.name),
                    lower_rvalue(L, s->as.let.init), s->line);
        return;
    }
    case ST_ASSIGN: {
        MirPlace *dest = mir_as_place(L->cg, s->as.assign.target);
        if (!dest)
            dest = pl_local("_");
        emit_assign(L, dest, lower_rvalue(L, s->as.assign.value), s->line);
        if (s->as.assign.target->kind == EX_IDENT) {
            char *left, *right;
            if (!(split_dotted(s->as.assign.target->as.ident.name, &left,
                               &right) &&
                  !import_try(L->cg, left))) {
                VarSym *v = var_find(L->cg, s->as.assign.target->as.ident.name);
                if (v)
                    v->moved = 0;
            }
        }
        return;
    }
    case ST_IF: {
        MirPlace *cond = lower_cond(L, s->as.if_stmt.cond);
        int then_bb = new_bb(L);
        int else_bb = new_bb(L);
        int join = new_bb(L);
        int base_n = L->ndefers;
        MirDefer *kept = NULL;
        int nkept = 0;
        emit_if(L, cond, then_bb, else_bb, s->line);
        L->cur = then_bb;
        var_scope_push(L->cg);
        block_in(L);
        lower_block(L, s->as.if_stmt.then_blk);
        block_out(L);
        var_scope_pop(L->cg);
        mir_collect_branch_defers(L, join, base_n, &kept, &nkept);
        emit_goto(L, join, s->line);
        L->ndefers = base_n;
        L->cur = else_bb;
        if (s->as.if_stmt.else_blk) {
            var_scope_push(L->cg);
            block_in(L);
            lower_block(L, s->as.if_stmt.else_blk);
            block_out(L);
            var_scope_pop(L->cg);
        }
        mir_collect_branch_defers(L, join, base_n, &kept, &nkept);
        emit_goto(L, join, s->line);
        L->ndefers = base_n;
        for (int k = 0; k < nkept; k++)
            mir_push_defer(L, kept[k]);
        L->cur = join;
        return;
    }
    case ST_WHILE: {
        int hdr = new_bb(L);
        int body = new_bb(L);
        int exit = new_bb(L);
        emit_goto(L, hdr, s->line);
        L->cur = hdr;
        MirPlace *cond = lower_cond(L, s->as.while_stmt.cond);
        emit_if(L, cond, body, exit, s->line);
        L->cur = body;
        push_loop(L, hdr, exit);
        var_scope_push(L->cg);
        L->loop_depth++;
        block_in(L);
        lower_stmts(L, s->as.while_stmt.body->stmts,
                    s->as.while_stmt.body->count);
        block_out(L);
        L->loop_depth--;
        var_scope_pop(L->cg);
        pop_loop(L);
        emit_goto(L, hdr, s->line);
        L->cur = exit;
        return;
    }
    case ST_FOR: {
        scope_open(L);
        add_local(L, s->as.for_stmt.name, "int");
        var_scope_push(L->cg);
        var_push(L->cg, s->as.for_stmt.name, "int");
        char *endn = fresh(L, "int");
        emit_assign(L, pl_local(s->as.for_stmt.name),
                    lower_rvalue(L, s->as.for_stmt.start), s->line);
        emit_assign(L, pl_local(endn), lower_rvalue(L, s->as.for_stmt.end),
                    s->line);
        int hdr = new_bb(L);
        int body = new_bb(L);
        int inc = new_bb(L);
        int exit = new_bb(L);
        emit_goto(L, hdr, s->line);
        L->cur = hdr;
        const char *op = s->as.for_stmt.inclusive ? "<=" : "<";
        Expr *cmp = ex_bin(op, ex_ident(s->as.for_stmt.name, s->line),
                           ex_ident(endn, s->line), s->line);
        MirPlace *cond = lower_cond(L, cmp);
        emit_if(L, cond, body, exit, s->line);
        L->cur = body;
        push_loop(L, inc, exit);
        var_scope_push(L->cg);
        L->loop_depth++;
        block_in(L);
        lower_stmts(L, s->as.for_stmt.body->stmts,
                    s->as.for_stmt.body->count);
        block_out(L);
        L->loop_depth--;
        var_scope_pop(L->cg);
        pop_loop(L);
        emit_goto(L, inc, s->line);
        L->cur = inc;
        Expr *plus = ex_bin("+", ex_ident(s->as.for_stmt.name, s->line),
                            ex_new(EX_INT, s->line), s->line);
        plus->as.binary.rhs->as.int_lit.value = 1;
        emit_assign(L, pl_local(s->as.for_stmt.name), rv_expr(plus), s->line);
        emit_goto(L, hdr, s->line);
        L->cur = exit;
        scope_close(L);
        var_scope_pop(L->cg);
        return;
    }
    case ST_FOR_IN: {
        const char *it = infer_type(L->cg, s->as.for_in.iter);
        const char *n1, *n2;
        var_scope_push(L->cg);
        scope_open(L);
        if (for_in_types(it, s->as.for_in.name2 != NULL, &n1, &n2)) {
            var_push(L->cg, s->as.for_in.name, n1);
            if (n2)
                var_push(L->cg, s->as.for_in.name2, n2);
        } else {
            n1 = "int";
        }
        add_local(L, s->as.for_in.name, n1);
        if (s->as.for_in.name2)
            add_local(L, s->as.for_in.name2, n2 ? n2 : "int");
        int hdr = new_bb(L);
        int body = new_bb(L);
        int exit = new_bb(L);
        emit_goto(L, hdr, s->line);
        L->cur = hdr;
        {
            MirTerm t;
            memset(&t, 0, sizeof(t));
            t.kind = MT_FOR_IN;
            t.line = s->line;
            t.iter = lower_rvalue(L, s->as.for_in.iter);
            t.name = xstrdup(s->as.for_in.name);
            t.name2 = s->as.for_in.name2 ? xstrdup(s->as.for_in.name2) : NULL;
            t.then_bb = body;
            t.else_bb = exit;
            set_term(L, t);
        }
        L->cur = body;
        push_loop(L, hdr, exit);
        var_scope_push(L->cg);
        L->loop_depth++;
        block_in(L);
        lower_block(L, s->as.for_in.body);
        block_out(L);
        L->loop_depth--;
        var_scope_pop(L->cg);
        pop_loop(L);
        emit_goto(L, hdr, s->line);
        L->cur = exit;
        scope_close(L);
        var_scope_pop(L->cg);
        return;
    }
    case ST_RETURN: {
        MirTerm t;
        memset(&t, 0, sizeof(t));
        t.kind = MT_RETURN;
        t.line = s->line;
        if (L->ndefers > 0) {
            if (s->as.ret.value) {
                const char *se = expect_push(L->cg, L->cg->cur_ret);
                const char *rt = L->cg->cur_ret
                                     ? L->cg->cur_ret
                                     : infer_type(L->cg, s->as.ret.value);
                MirRvalue *rv = lower_rvalue(L, s->as.ret.value);
                L->cg->expect = se;
                char *rv_tmp = fresh(L, rt);
                emit_assign(L, pl_local(rv_tmp), rv, s->line);
                emit_defers_exit_mir(L, s->line);
                t.ret = rv_use(pl_local(rv_tmp), s->line);
            } else {
                emit_defers_exit_mir(L, s->line);
            }
        } else {
            if (s->as.ret.value)
                t.ret = lower_rvalue(L, s->as.ret.value);
        }
        set_term(L, t);
        return;
    }
    case ST_BREAK: {
        if (L->nloops <= 0)
            cg_error(s->line, "'break' outside a loop or switch");
        LoopFrame *lf = &L->loops[L->nloops - 1];
        if (!lf->is_loop) {
            for (int k = lf->base_n; k < L->ndefers; k++)
                kept_push_defer_unique(&lf->break_defers, &lf->nbreak_defers,
                                       L->defers[k]);
        }
        emit_goto(L, lf->brk, s->line);
        return;
    }
    case ST_CONTINUE: {
        int i = L->nloops - 1;
        while (i >= 0 && !L->loops[i].is_loop)
            i--;
        if (i < 0)
            cg_error(s->line, "'continue' outside a loop");
        emit_goto(L, L->loops[i].cont, s->line);
        return;
    }
    case ST_EXPR:
        emit_eval(L, lower_rvalue(L, s->as.expr_stmt.expr), s->line);
        return;
    case ST_SPAWN:
        emit_eval(L, lower_rvalue(L, s->as.spawn.call), s->line);
        if (!sealed(L)) {
            MirBlock *b = &L->fn->blocks[L->cur];
            b->stmts[b->nstmts - 1]->spawn = 1;
        }
        return;
    case ST_GUARD_LET: {
        const char *et = infer_type(L->cg, s->as.guard_let.expr);
        char *inner = NULL;
        if (is_opt(et))
            inner = opt_inner(et);
        else if (is_result(et)) {
            char *tv, *tev;
            result_te(et, &tv, &tev);
            inner = tv;
        }
        MirPlace *cond = lower_cond(L, s->as.guard_let.expr);
        int ok_bb = new_bb(L);
        int else_bb = new_bb(L);
        emit_if(L, cond, ok_bb, else_bb, s->line);
        int base_n = L->ndefers;
        L->cur = else_bb;
        var_scope_push(L->cg);
        block_in(L);
        /* `else let e = err_of(r)` binds e for the whole else block, so
           this pass has to know about it too -- escape and move
           both declare it before walking the body, and MIR was the
           one that did not. A `let` inside the else block resolves its
           initializer's type through the var table, so referring to e
           there was rejected as an undefined variable even though the
           emitted C was fine. Using e directly (println, a call
           argument) happened to work, which is why this survived. */
        if (s->as.guard_let.err_name && is_result(et)) {
            char *gtv, *gtev;
            int eline = s->as.guard_let.err_line ? s->as.guard_let.err_line
                                                 : s->line;
            result_te(et, &gtv, &gtev);
            add_local(L, s->as.guard_let.err_name, gtev);
            var_redecl_check(L->cg, s->as.guard_let.err_name, eline);
            var_push(L->cg, s->as.guard_let.err_name, gtev);
        }
        lower_block(L, s->as.guard_let.body);
        block_out(L);
        var_scope_pop(L->cg);
        L->ndefers = base_n;
        L->cur = ok_bb;
        if (inner) {
            add_local(L, s->as.guard_let.name, inner);
            var_redecl_check(L->cg, s->as.guard_let.name, s->line);
            var_push(L->cg, s->as.guard_let.name, inner);
            emit_assign(L, pl_local(s->as.guard_let.name),
                        lower_rvalue(L, s->as.guard_let.expr), s->line);
        }
        return;
    }
    case ST_IF_LET: {
        const char *et = infer_type(L->cg, s->as.if_let.expr);
        char *inner = NULL;
        char *tev = NULL;
        if (is_opt(et))
            inner = opt_inner(et);
        else if (is_result(et)) {
            char *tv;
            result_te(et, &tv, &tev);
            inner = tv;
        }
        MirPlace *cond = lower_cond(L, s->as.if_let.expr);
        int then_bb = new_bb(L);
        int else_bb = new_bb(L);
        int join = new_bb(L);
        int base_n = L->ndefers;
        MirDefer *kept = NULL;
        int nkept = 0;
        emit_if(L, cond, then_bb, else_bb, s->line);
        L->cur = then_bb;
        var_scope_push(L->cg);
        block_in(L);
        if (inner) {
            add_local(L, s->as.if_let.name, inner);
            var_redecl_check(L->cg, s->as.if_let.name, s->line);
            var_push(L->cg, s->as.if_let.name, inner);
            emit_assign(L, pl_local(s->as.if_let.name),
                        lower_rvalue(L, s->as.if_let.expr), s->line);
        }
        lower_block(L, s->as.if_let.then_blk);
        block_out(L);
        var_scope_pop(L->cg);
        mir_collect_branch_defers(L, join, base_n, &kept, &nkept);
        emit_goto(L, join, s->line);
        L->ndefers = base_n;
        L->cur = else_bb;
        if (s->as.if_let.else_blk) {
            var_scope_push(L->cg);
            block_in(L);
            if (s->as.if_let.err_name && tev) {
                int eline = s->as.if_let.err_line ? s->as.if_let.err_line
                                                  : s->line;
                add_local(L, s->as.if_let.err_name, tev);
                var_redecl_check(L->cg, s->as.if_let.err_name, eline);
                var_push(L->cg, s->as.if_let.err_name, tev);
            }
            lower_block(L, s->as.if_let.else_blk);
            block_out(L);
            var_scope_pop(L->cg);
        }
        mir_collect_branch_defers(L, join, base_n, &kept, &nkept);
        emit_goto(L, join, s->line);
        L->ndefers = base_n;
        for (int k = 0; k < nkept; k++)
            mir_push_defer(L, kept[k]);
        L->cur = join;
        return;
    }
    case ST_DEFER: {
        if (L->loop_depth > 0)
            cg_error(s->line,
                     "cannot use 'defer' inside a loop: 'defer' is "
                     "function-scoped and runs only when the enclosing "
                     "function returns; move the loop body into a helper "
                     "function");
        DeferInfo *d = (DeferInfo *)s->as.defer_stmt.defer_info;
        if (!d) {
            d = defer_build_info(L->cg, s, L->next_defer_id);
            s->as.defer_stmt.defer_info = d;
        }
        int mid = L->next_defer_id++;
        MirDefer md;
        memset(&md, 0, sizeof(md));
        md.info = d;
        md.id = mid;
        md.line = s->line;
        md.nargs = d->nargs;

        Expr *call = s->as.defer_stmt.call;
        if (d->has_cal) {
            md.cal = xasprintf("_def_%d_cal", mid);
            mir_add_defer_slot(L, md.cal, d->cal_ty);
            if (call->as.call.callee) {
                emit_assign(L, pl_local(md.cal),
                            lower_rvalue(L, call->as.call.callee), s->line);
            } else if (d->method_name) {
                emit_assign(L, pl_local(md.cal),
                            rv_use(pl_field(pl_local(d->callee_name),
                                            d->method_name),
                                   s->line),
                            s->line);
            } else {
                emit_assign(L, pl_local(md.cal),
                            rv_use(pl_local(d->callee_name), s->line), s->line);
            }
        }
        if (d->has_recv) {
            md.recv = xasprintf("_def_%d_r", mid);
            mir_add_defer_slot(L, md.recv, d->recv_ty);
            char *ri = NULL;
            TypeWrap rw = type_wrap(d->recv_ty, &ri);
            int recv_is_ref = (rw == TW_REF || rw == TW_REFMUT);
            int recv_is_mut = (rw == TW_REFMUT);
            free(ri);
            if (d->is_method_expr) {
                if (recv_is_ref && expr_lvalue_for_borrow(call->as.method.recv)) {
                    MirPlace *rp = mir_as_place(L->cg, call->as.method.recv);
                    if (rp) {
                        const char *base_ty = infer_type(L->cg, call->as.method.recv);
                        char *bi = NULL;
                        TypeWrap bw = type_wrap(base_ty, &bi);
                        free(bi);
                        if (bw == TW_REF || bw == TW_REFMUT)
                            emit_assign(L, pl_local(md.recv),
                                        rv_use(rp, s->line), s->line);
                        else
                            emit_assign(L, pl_local(md.recv),
                                        rv_ref(rp, recv_is_mut, s->line),
                                        s->line);
                    } else {
                        emit_assign(L, pl_local(md.recv),
                                    lower_rvalue(L, call->as.method.recv),
                                    s->line);
                    }
                } else {
                    emit_assign(L, pl_local(md.recv),
                                lower_rvalue(L, call->as.method.recv), s->line);
                }
            } else if (d->recv_by_addr) {
                const char *base_ty =
                    infer_ident_name(L->cg, d->callee_name, s->line);
                int mut = (type_is_arena(base_ty) || type_is_link(base_ty))
                              ? 0
                              : recv_is_mut;
                emit_assign(L, pl_local(md.recv),
                            rv_ref(pl_local(d->callee_name), mut, s->line),
                            s->line);
            } else if (recv_is_ref) {
                const char *base_ty =
                    infer_ident_name(L->cg, d->callee_name, s->line);
                char *bi = NULL;
                TypeWrap bw = type_wrap(base_ty, &bi);
                free(bi);
                if (bw == TW_REF || bw == TW_REFMUT)
                    emit_assign(L, pl_local(md.recv),
                                rv_use(pl_local(d->callee_name), s->line),
                                s->line);
                else
                    emit_assign(L, pl_local(md.recv),
                                rv_ref(pl_local(d->callee_name), recv_is_mut,
                                       s->line),
                                s->line);
            } else {
                const char *base_ty =
                    infer_ident_name(L->cg, d->callee_name, s->line);
                char *bi = NULL;
                TypeWrap bw = type_wrap(base_ty, &bi);
                free(bi);
                if (bw == TW_OWN && rw == TW_NONE) {
                    emit_assign(L, pl_local(md.recv),
                                rv_use(pl_deref(pl_local(d->callee_name)),
                                       s->line),
                                s->line);
                } else {
                    emit_assign(L, pl_local(md.recv),
                                rv_use(pl_local(d->callee_name), s->line),
                                s->line);
                }
            }
        }
        if (d->nargs > 0) {
            Expr **args = d->is_method_expr ? call->as.method.args
                                            : call->as.call.args;
            md.args = (char **)xmalloc((size_t)d->nargs * sizeof(char *));
            for (int i = 0; i < d->nargs; i++) {
                if (i == 0 && d->is_send_static) {
                    md.args[i] = NULL;
                    continue;
                }
                md.args[i] = xasprintf("_def_%d_a%d", mid, i);
                mir_add_defer_slot(L, md.args[i], d->arg_tys[i]);
                const char *se = expect_push(L->cg, d->arg_tys[i]);
                MirRvalue *av = lower_rvalue(L, args[i]);
                L->cg->expect = se;
                emit_assign(L, pl_local(md.args[i]), av, s->line);
            }
        }
        mir_push_defer(L, md);
        return;
    }
    case ST_UNSAFE:
        block_in(L);
        lower_block(L, s->as.unsafe_blk.body);
        block_out(L);
        return;
    case ST_SELECT: {
        /* Every arm's channel (and a send arm's value) is evaluated
         * exactly once, before any of them can block -- so they are
         * lowered in the CURRENT block, not inside the arm. The arms
         * themselves are mutually exclusive successors, like if/else
         * with n+1 branches: a chain of two-way branches with no
         * condition, since nothing is read to choose. */
        int i;
        int join = new_bb(L);
        for (i = 0; i < s->as.select_stmt.ncases; i++) {
            SelectCase *sc = &s->as.select_stmt.cases[i];
            if (sc->guard)
                emit_eval(L, lower_rvalue(L, sc->guard), sc->line);
            if (sc->ch)
                emit_eval(L, lower_rvalue(L, sc->ch), sc->line);
            if (sc->val)
                emit_eval(L, lower_rvalue(L, sc->val), sc->line);
        }
        int head = L->cur;
        int base_n = L->ndefers;
        MirDefer *kept = NULL;
        int nkept = 0;
        for (i = 0; i < s->as.select_stmt.ncases; i++) {
            SelectCase *sc = &s->as.select_stmt.cases[i];
            int arm = new_bb(L);
            L->cur = head;
            if (i + 1 < s->as.select_stmt.ncases || s->as.select_stmt.def) {
                int next = new_bb(L);
                emit_if(L, NULL, arm, next, sc->line);
                head = next;
            } else {
                emit_goto(L, arm, sc->line);
            }
            L->fn->blocks[arm].select_arm = 1;
            L->cur = arm;
            L->ndefers = base_n;
            var_scope_push(L->cg);
            block_in(L);
            if (sc->bind) {
                const char *ct = infer_type(L->cg, sc->ch);
                char *elem = chan_elem(ct);
                char *ot = xasprintf("opt[%s]", elem);
                add_local(L, sc->bind, ot);
                var_redecl_check(L->cg, sc->bind, sc->line);
                var_push(L->cg, sc->bind, ot);
            }
            lower_block(L, sc->body);
            block_out(L);
            var_scope_pop(L->cg);
            mir_collect_branch_defers(L, join, base_n, &kept, &nkept);
            emit_goto(L, join, sc->line);
        }
        if (s->as.select_stmt.def) {
            L->fn->blocks[head].select_arm = 1;
            L->cur = head;
            L->ndefers = base_n;
            var_scope_push(L->cg);
            block_in(L);
            lower_block(L, s->as.select_stmt.def);
            block_out(L);
            var_scope_pop(L->cg);
            mir_collect_branch_defers(L, join, base_n, &kept, &nkept);
            emit_goto(L, join, s->line);
        }
        L->ndefers = base_n;
        for (int k = 0; k < nkept; k++)
            mir_push_defer(L, kept[k]);
        L->cur = join;
        return;
    }
    case ST_SWITCH: {
        /* Desugared to an if-ladder over synthetic `sv == label`
         * comparisons (labels are validated literals, so every one
         * supports `==`): the borrow checker reasons about exclusive
         * arms and break-to-join exactly like if/else with n+1
         * branches. The scrutinee is evaluated once into a temp. */
        const char *st = infer_type(L->cg, s->as.switch_stmt.scrut);
        EnumDef *ed = is_tagged_enum(L->cg, st) ? enum_find_canon(L->cg, st) : NULL;
        char *sv = fresh(L, st);
        emit_assign(L, pl_local(sv),
                    lower_rvalue(L, s->as.switch_stmt.scrut), s->line);
        int join = new_bb(L);
        int base_n = L->ndefers;
        MirDefer *kept = NULL;
        int nkept = 0;
        for (int i = 0; i < s->as.switch_stmt.ncases; i++) {
            SwitchCase *sc = &s->as.switch_stmt.cases[i];
            int body = new_bb(L);
            for (int j = 0; j < sc->nvals; j++) {
                int next = new_bb(L);
                Expr *cmp = ex_bin("==", ex_ident(sv, s->line),
                                   sc->vals[j], s->line);
                MirPlace *cond = lower_cond(L, cmp);
                emit_if(L, cond, body, next, s->line);
                L->cur = next;
            }
            int tail = L->cur;
            L->cur = body;
            L->ndefers = base_n;
            push_switch(L, join, base_n);
            var_scope_push(L->cg);
            block_in(L);
            if (ed && sc->nbindings > 0) {
                int vidx = (int)sc->vals[0]->as.int_lit.value;
                for (int k = 0; k < sc->nbindings; k++) {
                    if (!strcmp(sc->bindings[k], "_"))
                        continue;
                    const char *bt = ed->v_types[vidx][k];
                    add_local(L, sc->bindings[k], bt);
                    var_redecl_check(L->cg, sc->bindings[k], sc->line);
                    var_push(L->cg, sc->bindings[k], bt);
                    emit_assign(L, pl_local(sc->bindings[k]),
                                rv_use(pl_local(sv), sc->line), sc->line);
                }
            }
            lower_block(L, sc->body);
            block_out(L);
            var_scope_pop(L->cg);
            {
                LoopFrame *sw = &L->loops[L->nloops - 1];
                for (int k = 0; k < sw->nbreak_defers; k++)
                    kept_push_defer_unique(&kept, &nkept, sw->break_defers[k]);
                free(sw->break_defers);
            }
            pop_loop(L);
            mir_collect_branch_defers(L, join, base_n, &kept, &nkept);
            emit_goto(L, join, s->line);
            L->cur = tail; /* the next case is tried when this one fails */
        }
        if (s->as.switch_stmt.def) {
            int d = new_bb(L);
            emit_goto(L, d, s->line);
            L->cur = d;
            L->ndefers = base_n;
            push_switch(L, join, base_n);
            var_scope_push(L->cg);
            block_in(L);
            lower_block(L, s->as.switch_stmt.def);
            block_out(L);
            var_scope_pop(L->cg);
            {
                LoopFrame *sw = &L->loops[L->nloops - 1];
                for (int k = 0; k < sw->nbreak_defers; k++)
                    kept_push_defer_unique(&kept, &nkept, sw->break_defers[k]);
                free(sw->break_defers);
            }
            pop_loop(L);
            mir_collect_branch_defers(L, join, base_n, &kept, &nkept);
            emit_goto(L, join, s->line);
        } else {
            emit_goto(L, join, s->line);
        }
        L->ndefers = base_n;
        for (int k = 0; k < nkept; k++)
            mir_push_defer(L, kept[k]);
        L->cur = join;
        return;
    }
    case ST_STRUCT:
    case ST_ENUM:
    case ST_IMPL:
        return;
    }
}

static MirRvalue *lower_switch_value(Lower *L, Expr *e) {
    /* Expression form: same if-ladder, but every arm assigns its
     * value into a shared result temp. */
    const char *st = infer_type(L->cg, e->as.switch_expr.scrut);
    EnumDef *ed = is_tagged_enum(L->cg, st) ? enum_find_canon(L->cg, st) : NULL;
    const char *t = infer_type(L->cg, e);
    char *sv = fresh(L, st);
    emit_assign(L, pl_local(sv), lower_rvalue(L, e->as.switch_expr.scrut),
                e->line);
    char *tmp = fresh(L, t);
    int join = new_bb(L);
    for (int i = 0; i < e->as.switch_expr.ncases; i++) {
        SwitchExprCase *sc = &e->as.switch_expr.cases[i];
        int body = new_bb(L);
        for (int j = 0; j < sc->nvals; j++) {
            int next = new_bb(L);
            Expr *cmp = ex_bin("==", ex_ident(sv, e->line), sc->vals[j],
                               e->line);
            MirPlace *cond = lower_cond(L, cmp);
            emit_if(L, cond, body, next, e->line);
            L->cur = next;
        }
        int tail = L->cur;
        L->cur = body;
        push_switch(L, join, L->ndefers);
        int pushed = 0;
        if (ed && sc->nbindings > 0) {
            var_scope_push(L->cg);
            block_in(L);
            pushed = 1;
            int vidx = (int)sc->vals[0]->as.int_lit.value;
            for (int k = 0; k < sc->nbindings; k++) {
                if (!strcmp(sc->bindings[k], "_"))
                    continue;
                const char *bt = ed->v_types[vidx][k];
                add_local(L, sc->bindings[k], bt);
                var_redecl_check(L->cg, sc->bindings[k], sc->line);
                var_push(L->cg, sc->bindings[k], bt);
                emit_assign(L, pl_local(sc->bindings[k]),
                            rv_use(pl_local(sv), sc->line), sc->line);
            }
        }
        emit_assign(L, pl_local(tmp), lower_rvalue(L, sc->value), e->line);
        if (pushed) {
            block_out(L);
            var_scope_pop(L->cg);
        }
        pop_loop(L);
        emit_goto(L, join, e->line);
        L->cur = tail;
    }
    if (e->as.switch_expr.def) {
        int d = new_bb(L);
        emit_goto(L, d, e->line);
        L->cur = d;
        push_switch(L, join, L->ndefers);
        emit_assign(L, pl_local(tmp),
                    lower_rvalue(L, e->as.switch_expr.def), e->line);
        pop_loop(L);
        emit_goto(L, join, e->line);
    } else {
        emit_goto(L, join, e->line);
    }
    L->cur = join;
    return rv_use(pl_local(tmp), e->line);
}

static void lower_stmts(Lower *L, Stmt **stmts, int count) {
    for (int i = 0; i < count; i++)
        lower_stmt(L, stmts[i]);
}

static void lower_block(Lower *L, Block *b) {
    lower_stmts(L, b->stmts, b->count);
}

static MirFn *lower_fn(CG *cg, const char *pkg, const char *name, Block *body,
                       char **params, const char **param_types, int nparams) {
    MirFn *fn = (MirFn *)xmalloc(sizeof(MirFn));
    memset(fn, 0, sizeof(MirFn));
    fn->pkg = xstrdup(pkg);
    fn->name = xstrdup(name);
    Lower L;
    memset(&L, 0, sizeof(L));
    L.cg = cg;
    L.fn = fn;
    scope_open(&L);
    L.cur = new_bb(&L);
    var_scope_reset(cg);
    var_scope_push(cg);
    for (int i = 0; i < nparams; i++) {
        add_local(&L, params[i], param_types[i]);
        var_push(cg, params[i], param_types[i]);
    }
    lower_stmts(&L, body->stmts, body->count);
    if (!sealed(&L)) {
        if (L.ndefers > 0)
            emit_defers_exit_mir(&L, 0);
        MirTerm t;
        memset(&t, 0, sizeof(t));
        t.kind = MT_RETURN;
        set_term(&L, t);
    }
    for (int i = 0; i < fn->nblocks; i++) {
        if (fn->blocks[i].term.kind == MT_NONE)
            fn->blocks[i].term.kind = MT_UNREACHABLE;
    }
    return fn;
}

static void mir_push(CG *cg, MirFn *fn) {
    if (cg->mirs.count == cg->mirs.cap) {
        cg->mirs.cap = cg->mirs.cap ? cg->mirs.cap * 2 : 8;
        cg->mirs.items = (MirFn **)xrealloc(cg->mirs.items,
                                            (size_t)cg->mirs.cap *
                                                sizeof(MirFn *));
    }
    cg->mirs.items[cg->mirs.count++] = fn;
}

void compute_mir(CG *cg, Package *pkgs, int npkgs, int main_index) {
    cg->mirs.count = 0;
    FuncCursor fc;
    func_cursor_init(&fc);
    while (func_cursor_next(cg, pkgs, npkgs, &fc, 0)) {
        func_cursor_enter(cg, &fc);
        FuncDecl *f = fc.fn;
        char *fname = fc.impl_struct
                          ? xasprintf("%s.%s", fc.impl_struct, f->name)
                          : f->name;
        MirFn *mf = lower_fn(cg, fc.pkg->name, fname, f->body, f->params,
                             fc.sig->param_slang, f->nparams);
        mf->tenv = fc.tenv;
        mf->sig = fc.sig;
        mir_push(cg, mf);
        cg->in_function = 0;
    }
    cg->in_function = 1;
    cg->cur_ret = NULL;
    cg->cur_pkg = pkgs[main_index].name;
    mir_push(cg, lower_fn(cg, pkgs[main_index].name, "main",
                          program_body(&pkgs[main_index]), NULL, NULL, 0));
    cg->in_function = 0;
}

static void dump_place(FILE *out, MirPlace *p) {
    if (!p) {
        fputs("_", out);
        return;
    }
    switch (p->kind) {
    case MP_LOCAL:
        fputs(p->as.local, out);
        return;
    case MP_FIELD:
        dump_place(out, p->as.field.base);
        fprintf(out, ".%s", p->as.field.field);
        return;
    case MP_DEREF:
        fputs("(*", out);
        dump_place(out, p->as.deref);
        fputs(")", out);
        return;
    case MP_INDEX:
        dump_place(out, p->as.index.base);
        fputs("[_]", out);
        return;
    }
}

static void dump_rvalue(FILE *out, MirRvalue *r) {
    if (!r) {
        fputs("_", out);
        return;
    }
    switch (r->kind) {
    case MR_USE:
        dump_place(out, r->place);
        return;
    case MR_REF:
        fputs("&", out);
        dump_place(out, r->place);
        return;
    case MR_REFMUT:
        fputs("&mut ", out);
        dump_place(out, r->place);
        return;
    case MR_EXPR:
        switch (r->expr->kind) {
        case EX_INT:
            fprintf(out, "%lld", r->expr->as.int_lit.value);
            return;
        case EX_BOOL:
            fputs(r->expr->as.bool_lit.value ? "true" : "false", out);
            return;
        case EX_IDENT:
            fputs(r->expr->as.ident.name, out);
            return;
        case EX_CALL:
            fprintf(out, "call %s", r->expr->as.call.name);
            return;
        case EX_METHOD:
            fprintf(out, "method %s", r->expr->as.method.name);
            return;
        case EX_SPAWN:
            fprintf(out, "spawn %s", r->expr->as.spawn.call->as.call.name);
            return;
        case EX_BINARY:
            fprintf(out, "(%s)", r->expr->as.binary.op);
            return;
        case EX_STRUCTLIT:
            fprintf(out, "struct %s", r->expr->as.structlit.tyname);
            return;
        default:
            fputs("expr", out);
            return;
        }
    }
}

static void dump_fn(FILE *out, MirFn *fn) {
    fprintf(out, "fn %s.%s\n", fn->pkg, fn->name);
    for (int i = 0; i < fn->nlocals; i++)
        fprintf(out, "  local %s: %s\n", fn->locals[i].name,
                fn->locals[i].ty ? fn->locals[i].ty : "?");
    for (int b = 0; b < fn->nblocks; b++) {
        MirBlock *bb = &fn->blocks[b];
        fprintf(out, "  bb%d:\n", b);
        for (int i = 0; i < bb->nstmts; i++) {
            MirStmt *s = bb->stmts[i];
            fputs("    ", out);
            if (s->kind == MS_ASSIGN) {
                dump_place(out, s->dest);
                fputs(" = ", out);
                dump_rvalue(out, s->src);
            } else {
                fputs("eval ", out);
                dump_rvalue(out, s->src);
            }
            fputc('\n', out);
        }
        fputs("    ", out);
        switch (bb->term.kind) {
        case MT_GOTO:
            fprintf(out, "goto bb%d\n", bb->term.target);
            break;
        case MT_IF:
            fputs(bb->term.cond ? "if " : "select", out);
            if (bb->term.cond)
                dump_place(out, bb->term.cond);
            fprintf(out, " -> bb%d bb%d\n", bb->term.then_bb, bb->term.else_bb);
            break;
        case MT_RETURN:
            fputs("return", out);
            if (bb->term.ret) {
                fputs(" ", out);
                dump_rvalue(out, bb->term.ret);
            }
            fputc('\n', out);
            break;
        case MT_FOR_IN:
            fputs("for-in ", out);
            dump_rvalue(out, bb->term.iter);
            fprintf(out, " -> bb%d bb%d\n", bb->term.then_bb, bb->term.else_bb);
            break;
        case MT_UNREACHABLE:
            fputs("unreachable\n", out);
            break;
        default:
            fputs("?\n", out);
            break;
        }
    }
}

void dump_mir(Package *pkgs, int npkgs, int main_index, FILE *out) {
    CG cg;
    memset(&cg, 0, sizeof(cg));
    for (int i = 0; i < npkgs; i++) {
        if (!pkgs[i].native)
            continue;
        cg.nat_pkgs = (char **)xrealloc(
            cg.nat_pkgs, (size_t)(cg.nnat + 1) * sizeof(char *));
        cg.nat_pkgs[cg.nnat++] = pkgs[i].name;
    }
    collect_decls(&cg, pkgs, npkgs);
    /* Same rewrite codegen_program runs before anything walks the
     * tree: without it every enum reference
     * dies as "undefined variable". */
    resolve_enum_refs(&cg, pkgs, npkgs);
    StrBuf scratch;
    sb_init(&scratch);
    cg.out = &scratch;
    gen_whole_program(&cg, pkgs, npkgs, main_index);
    free(scratch.data);
    compute_mir(&cg, pkgs, npkgs, main_index);
    for (int i = 0; i < cg.mirs.count; i++)
        dump_fn(out, cg.mirs.items[i]);
}
