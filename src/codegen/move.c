#include "internal.h"
#include "../diag.h"

#include <string.h>

static char *drop_flag(const char *name) {
    return xasprintf("_sl_d_%s", sanitize_ident(name));
}

static VarSym *local_of(CG *cg, const char *name) {
    return var_find(cg, name);
}

static void use_ident(CG *cg, const char *name, int line, int as_place) {
    VarSym *v = local_of(cg, name);
    if (!v || type_is_copy(cg, v->slang))
        return;
    if (v->moved)
        cg_error(line, "use of moved value '%s'", name);
    if (!as_place)
        v->moved = 1;
}

static void check_place(CG *cg, Expr *e);
static void check_rvalue(CG *cg, Expr *e);
static int *snap_moved(CG *cg, int n);
static void restore_moved(CG *cg, int *s, int n);
static void join_moved(CG *cg, int *a, int *b, int n);

static void cannot_move_out(int line, const char *what) {
    cg_error(line, "cannot move out of %s", what);
}

static void check_place(CG *cg, Expr *e) {
    switch (e->kind) {
    case EX_IDENT: {
        char *left, *right;
        if (split_dotted(e->as.ident.name, &left, &right) &&
            !import_try(cg, left)) {
            use_ident(cg, left, e->line, 1);
            return;
        }
        use_ident(cg, e->as.ident.name, e->line, 1);
        return;
    }
    case EX_FIELD:
        check_place(cg, e->as.field.base);
        return;
    case EX_UNARY:
        check_place(cg, e->as.unary.operand);
        return;
    case EX_INDEX:
        check_place(cg, e->as.index.base);
        check_rvalue(cg, e->as.index.index);
        return;
    default:
        check_rvalue(cg, e);
        return;
    }
}

static int method_value_self(CG *cg, Expr *call, const char *name) {
    char *left, *right;
    if (!split_dotted(call->as.call.name, &left, &right))
        return 0;
    if (import_try(cg, left))
        return 0;
    if (strcmp(left, name))
        return 0;
    const char *recv_t = infer_ident_name(cg, left, call->line);
    if (type_is_arena(recv_t) || type_is_link(recv_t) || type_is_trip(recv_t))
        return 1;
    StructDef *sd = struct_of_type(cg, recv_t);
    if (!sd)
        return 0;
    FuncSig *sig = method_find(cg, sd, right, call->line);
    if (!sig || sig->nparams < 1)
        return 0;
    const char *self_t = sig->param_slang[0];
    char *inner = NULL;
    TypeWrap sw = type_wrap(self_t, &inner);
    free(inner);
    if (sw == TW_REF || sw == TW_REFMUT)
        return 1;
    if (sw != TW_NONE)
        return 0;
    if (struct_type_is_gc(cg, self_t))
        return 0;
    return type_is_copy(cg, self_t);
}

/* The receiver of an EX_METHOD, the way method_value_self answers it for
 * a bare `p.m()`: is `self` a plain, Copy value struct or borrowed
 * reference (read in place, so the receiver is not consumed)? */
static int recv_value_self(CG *cg, Expr *call) {
    const char *recv_t = infer_type(cg, call->as.method.recv);
    if (type_is_arena(recv_t) || type_is_link(recv_t) || type_is_trip(recv_t))
        return 1;
    StructDef *sd = struct_of_type(cg, recv_t);
    if (!sd)
        return 0;
    FuncSig *sig = method_find(cg, sd, call->as.method.name, call->line);
    if (!sig || sig->nparams < 1)
        return 0; /* a fn-typed field: the value is called, not consumed */
    const char *self_t = sig->param_slang[0];
    char *inner = NULL;
    TypeWrap sw = type_wrap(self_t, &inner);
    free(inner);
    if (sw == TW_REF || sw == TW_REFMUT)
        return 1;
    if (sw != TW_NONE)
        return 0;
    if (struct_type_is_gc(cg, self_t))
        return 0;
    return type_is_copy(cg, self_t);
}

static void check_rvalue(CG *cg, Expr *e) {
    switch (e->kind) {
    case EX_INT:
    case EX_FLOAT:
    case EX_STRING:
    case EX_BYTES:
    case EX_BOOL:
        return;
    case EX_IDENT: {
        char *left, *right;
        if (split_dotted(e->as.ident.name, &left, &right) &&
            !import_try(cg, left)) {
            use_ident(cg, left, e->line, 1);
            const char *bt = infer_ident_name(cg, left, e->line);
            StructDef *sd = struct_of_type(cg, bt);
            if (sd) {
                for (int i = 0; i < sd->nfields; i++) {
                    if (!strcmp(sd->fields[i], right) &&
                        !type_is_copy(cg, sd->ftypes[i]))
                        cannot_move_out(e->line, "a field");
                }
            }
            return;
        }
        use_ident(cg, e->as.ident.name, e->line, 0);
        return;
    }
    case EX_FIELD: {
        check_place(cg, e->as.field.base);
        const char *bt = infer_type(cg, e->as.field.base);
        StructDef *sd = struct_of_type(cg, bt);
        if (sd) {
            for (int i = 0; i < sd->nfields; i++) {
                if (!strcmp(sd->fields[i], e->as.field.name) &&
                    !type_is_copy(cg, sd->ftypes[i]))
                    cannot_move_out(e->line, "a field");
            }
        }
        return;
    }
    case EX_UNARY:
        if (!strcmp(e->as.unary.op, "*")) {
            check_place(cg, e->as.unary.operand);
            const char *t = infer_type(cg, e);
            if (!type_is_copy(cg, t))
                cannot_move_out(e->line, "a dereference");
            return;
        }
        if (!strcmp(e->as.unary.op, "&") || !strcmp(e->as.unary.op, "&mut")) {
            check_place(cg, e->as.unary.operand);
            return;
        }
        check_rvalue(cg, e->as.unary.operand);
        return;
    case EX_BINARY:
        check_rvalue(cg, e->as.binary.lhs);
        check_rvalue(cg, e->as.binary.rhs);
        return;
    case EX_CAST:
        check_rvalue(cg, e->as.cast.operand);
        return;
    case EX_INDEX:
        check_place(cg, e->as.index.base);
        check_rvalue(cg, e->as.index.index);
        return;
    case EX_SLICE:
        check_place(cg, e->as.slice.base);
        if (e->as.slice.start)
            check_rvalue(cg, e->as.slice.start);
        if (e->as.slice.end)
            check_rvalue(cg, e->as.slice.end);
        return;
    case EX_LIST:
        for (int i = 0; i < e->as.list.nelems; i++)
            check_rvalue(cg, e->as.list.elems[i]);
        return;
    case EX_MAPLIT:
        for (int i = 0; i < e->as.maplit.npairs; i++) {
            check_rvalue(cg, e->as.maplit.keys[i]);
            check_rvalue(cg, e->as.maplit.vals[i]);
        }
        return;
    case EX_STRUCTLIT:
        for (int i = 0; i < e->as.structlit.nfields; i++)
            check_rvalue(cg, e->as.structlit.vals[i]);
        return;
    case EX_SPAWN:
        check_rvalue(cg, e->as.spawn.call);
        return;
    case EX_SWITCH: {
        /* The scrutinee and labels run before any arm; the arms are
         * mutually exclusive, so each is checked from the same
         * pre-switch state and the result is the union -- the same
         * shape as ST_IF/ST_SELECT above, at expression level. */
        check_rvalue(cg, e->as.switch_expr.scrut);
        int n = cg->vars.count;
        int *before = snap_moved(cg, n);
        int *acc = NULL;
        for (int i = 0; i < e->as.switch_expr.ncases; i++) {
            for (int j = 0; j < e->as.switch_expr.cases[i].nvals; j++)
                check_rvalue(cg, e->as.switch_expr.cases[i].vals[j]);
        }
        const char *st = infer_type(cg, e->as.switch_expr.scrut);
        EnumDef *ed = is_tagged_enum(cg, st) ? enum_find_canon(cg, st) : NULL;
        for (int i = 0; i < e->as.switch_expr.ncases; i++) {
            SwitchExprCase *sc = &e->as.switch_expr.cases[i];
            int *arm;
            restore_moved(cg, before, n);
            int pushed = 0;
            if (ed && sc->nbindings > 0) {
                var_scope_push(cg);
                pushed = 1;
                int vidx = (int)sc->vals[0]->as.int_lit.value;
                for (int k = 0; k < sc->nbindings; k++) {
                    if (!strcmp(sc->bindings[k], "_"))
                        continue;
                    var_redecl_check(cg, sc->bindings[k], sc->line);
                    var_push(cg, sc->bindings[k], ed->v_types[vidx][k]);
                }
            }
            check_rvalue(cg, sc->value);
            if (pushed)
                var_scope_pop(cg);
            arm = snap_moved(cg, n);
            if (!acc) {
                acc = arm;
            } else {
                join_moved(cg, acc, arm, n);
                acc = snap_moved(cg, n);
            }
        }
        if (e->as.switch_expr.def) {
            int *d;
            restore_moved(cg, before, n);
            check_rvalue(cg, e->as.switch_expr.def);
            d = snap_moved(cg, n);
            if (!acc) {
                acc = d;
            } else {
                join_moved(cg, acc, d, n);
                acc = snap_moved(cg, n);
            }
        }
        if (!acc)
            acc = before;
        restore_moved(cg, acc, n);
        return;
    }
    case EX_CALL: {
        char *left, *right;
        if (split_dotted(e->as.call.name, &left, &right) &&
            !import_try(cg, left)) {
            if (method_value_self(cg, e, left))
                use_ident(cg, left, e->line, 1);
            else
                use_ident(cg, left, e->line, 0);
        }
        /* a call through a function value: the callee expression is used
         * (and can name a moved value) like any other operand */
        if (e->as.call.callee)
            check_rvalue(cg, e->as.call.callee);
        for (int i = 0; i < e->as.call.nargs; i++)
            check_rvalue(cg, e->as.call.args[i]);
        return;
    }
    case EX_METHOD:
        /* Same rule as the EX_CALL case for a bare receiver, applied to an
         * expression: a method that reads `self` in place only uses the
         * receiver as a place; any other consumes it, which for a field or
         * an index is "cannot move out of ...". */
        if (recv_value_self(cg, e))
            check_place(cg, e->as.method.recv);
        else
            check_rvalue(cg, e->as.method.recv);
        for (int i = 0; i < e->as.method.nargs; i++)
            check_rvalue(cg, e->as.method.args[i]);
        return;
    }
}

static int *snap_moved(CG *cg, int n) {
    int *s = (int *)xmalloc((size_t)(n > 0 ? n : 1) * sizeof(int));
    for (int i = 0; i < n; i++)
        s[i] = cg->vars.items[i].moved;
    return s;
}

static void restore_moved(CG *cg, int *s, int n) {
    for (int i = 0; i < n; i++)
        cg->vars.items[i].moved = s[i];
}

static void join_moved(CG *cg, int *a, int *b, int n) {
    for (int i = 0; i < n; i++)
        cg->vars.items[i].moved = a[i] || b[i];
}

static void check_block(CG *cg, Block *b);
static void check_stmts(CG *cg, Stmt **stmts, int count);

/* Path sensitivity. `mv_dead` is set when control cannot reach the
 * statement after the one just checked: a return, a break or continue,
 * or a call that never returns. A branch that ends dead does not take
 * part in the join after an if, switch or select, so a move on a path
 * that leaves cannot make a later use an error. A break or continue
 * hands its state to the enclosing loop (MvLoop.carry), which joins it
 * into both the next iteration and the state after the loop. */
static int mv_dead;

typedef struct MvLoop {
    int *carry;
    int n;
    struct MvLoop *up;
} MvLoop;

static MvLoop *mv_loop;

typedef struct MvSwitch {
    int *carry;
    int n;
    int broken;
    struct MvSwitch *up;
} MvSwitch;

/* break inside a switch leaves only the switch: its moved state joins
 * with the switch's falling-through arms */
static MvSwitch *mv_switch;

static void loop_carry(CG *cg) {
    if (!mv_loop)
        return;
    for (int i = 0; i < mv_loop->n; i++)
        mv_loop->carry[i] |= cg->vars.items[i].moved;
}

/* Join of mutually exclusive arms: each arm is checked from the same
 * state, and afterwards Arms holds the union of the arms that fall
 * through. */
typedef struct {
    int *acc;
    int live;
} Arms;

static void arms_add(CG *cg, Arms *a, int n) {
    if (mv_dead) {
        mv_dead = 0;
        return;
    }
    int *arm = snap_moved(cg, n);
    if (!a->acc) {
        a->acc = arm;
    } else {
        for (int i = 0; i < n; i++)
            a->acc[i] |= arm[i];
    }
    a->live = 1;
}

/* Leaves cg holding the join; when no arm falls through, the code after
 * is unreachable and stays dead. */
static void arms_end(CG *cg, Arms *a, int *before, int n) {
    if (a->live) {
        restore_moved(cg, a->acc, n);
        mv_dead = 0;
    } else {
        restore_moved(cg, before, n);
        mv_dead = 1;
    }
}

/* One loop body to a fixed point. The state at the top of an iteration
 * is the entry state joined with every way back to it: the body's end
 * when it falls through, and each break or continue. The state after
 * the loop is the same join (the loop can exit at its condition, or by a
 * break), so it is left in cg. */
typedef void (*mv_body_fn)(CG *cg, void *ctx);

static void check_loop(CG *cg, int n, mv_body_fn body, void *ctx) {
    MvLoop lp;
    lp.n = n;
    lp.carry = (int *)xmalloc((size_t)(n > 0 ? n : 1) * sizeof(int));
    memset(lp.carry, 0, (size_t)(n > 0 ? n : 1) * sizeof(int));
    lp.up = mv_loop;
    MvSwitch *saved_sw = mv_switch;
    mv_loop = &lp;
    mv_switch = NULL;
    for (;;) {
        int *start = snap_moved(cg, n);
        mv_dead = 0;
        body(cg, ctx);
        int changed = 0;
        for (int i = 0; i < n; i++) {
            int j = start[i] || lp.carry[i] ||
                    (!mv_dead && cg->vars.items[i].moved);
            if (j != start[i])
                changed = 1;
            cg->vars.items[i].moved = j;
        }
        if (!changed)
            break;
    }
    mv_loop = lp.up;
    mv_switch = saved_sw;
    mv_dead = 0;
}

typedef struct {
    Stmt **stmts;
    int count;
    Block *blk;
} LoopBody;

static void loop_body(CG *cg, void *ctx) {
    LoopBody *lb = (LoopBody *)ctx;
    var_scope_push(cg);
    if (lb->blk)
        check_block(cg, lb->blk);
    else
        check_stmts(cg, lb->stmts, lb->count);
    var_scope_pop(cg);
}


static void check_stmt(CG *cg, Stmt *s) {
    if (s->file)
        diag_file = s->file;
    switch (s->kind) {
    case ST_LET: {
        Expr *init = s->as.let.init;
        if (!((init->kind == EX_LIST && init->as.list.nelems == 0) ||
              (init->kind == EX_MAPLIT && init->as.maplit.npairs == 0)))
            check_rvalue(cg, init);
        const char *ann = s->as.let.type_ann;
        if (ann)
            ann = canon_type(cg, ann, s->line);
        const char *t = ann;
        if (!t && !((init->kind == EX_LIST && init->as.list.nelems == 0) ||
                    (init->kind == EX_MAPLIT && init->as.maplit.npairs == 0))) {
            const char *saved = expect_push(cg, ann);
            t = infer_type(cg, init);
            cg->expect = saved;
        }
        var_redecl_check(cg, s->as.let.name, s->line);
        var_push(cg, s->as.let.name, t);
        return;
    }
    case ST_ASSIGN: {
        Expr *tgt = s->as.assign.target;
        check_rvalue(cg, s->as.assign.value);
        if (tgt->kind == EX_IDENT) {
            char *left, *right;
            if (split_dotted(tgt->as.ident.name, &left, &right) &&
                !import_try(cg, left)) {
                use_ident(cg, left, s->line, 1);
                return;
            }
            VarSym *v = local_of(cg, tgt->as.ident.name);
            if (v)
                v->moved = 0;
            return;
        }
        check_place(cg, tgt);
        return;
    }
    case ST_SELECT: {
        /* The arms are mutually exclusive, so a move inside one must
         * not be visible to the others -- each starts from the same
         * pre-select state, exactly like if/else, and the joined
         * result is the union of the arms that fall through. */
        int i, n;
        int *before;
        Arms arms = {0};
        for (i = 0; i < s->as.select_stmt.ncases; i++) {
            SelectCase *sc = &s->as.select_stmt.cases[i];
            if (sc->guard)
                check_rvalue(cg, sc->guard);
            if (sc->ch)
                check_rvalue(cg, sc->ch);
            if (sc->val)
                check_rvalue(cg, sc->val);
        }
        n = cg->vars.count;
        before = snap_moved(cg, n);
        for (i = 0; i < s->as.select_stmt.ncases; i++) {
            SelectCase *sc = &s->as.select_stmt.cases[i];
            restore_moved(cg, before, n);
            var_scope_push(cg);
            if (sc->bind) {
                const char *ct = infer_type(cg, sc->ch);
                var_redecl_check(cg, sc->bind, sc->line);
                var_push(cg, sc->bind,
                         xasprintf("opt[%s]", chan_elem(ct)));
            }
            check_block(cg, sc->body);
            var_scope_pop(cg);
            arms_add(cg, &arms, n);
        }
        if (s->as.select_stmt.def) {
            restore_moved(cg, before, n);
            check_block(cg, s->as.select_stmt.def);
            arms_add(cg, &arms, n);
        }
        arms_end(cg, &arms, before, n);
        return;
    }
    case ST_IF: {
        check_rvalue(cg, s->as.if_stmt.cond);
        int n = cg->vars.count;
        int *before = snap_moved(cg, n);
        Arms arms = {0};
        check_block(cg, s->as.if_stmt.then_blk);
        arms_add(cg, &arms, n);
        restore_moved(cg, before, n);
        if (s->as.if_stmt.else_blk)
            check_block(cg, s->as.if_stmt.else_blk);
        arms_add(cg, &arms, n);
        arms_end(cg, &arms, before, n);
        return;
    }
    case ST_SWITCH: {
        /* Same exclusivity shape as ST_IF/ST_SELECT: the scrutinee
         * runs once up front; each arm starts from the same
         * pre-switch state; without a `default` the "no arm runs"
         * path keeps the pre-switch state. */
        check_rvalue(cg, s->as.switch_stmt.scrut);
        int n = cg->vars.count;
        int *before = snap_moved(cg, n);
        Arms arms = {0};
        for (int i = 0; i < s->as.switch_stmt.ncases; i++) {
            for (int j = 0; j < s->as.switch_stmt.cases[i].nvals; j++)
                check_rvalue(cg, s->as.switch_stmt.cases[i].vals[j]);
        }
        MvSwitch sw;
        sw.n = n;
        sw.carry = (int *)xmalloc((size_t)(n > 0 ? n : 1) * sizeof(int));
        memset(sw.carry, 0, (size_t)(n > 0 ? n : 1) * sizeof(int));
        sw.broken = 0;
        sw.up = mv_switch;
        mv_switch = &sw;
        const char *st = infer_type(cg, s->as.switch_stmt.scrut);
        EnumDef *ed = is_tagged_enum(cg, st) ? enum_find_canon(cg, st) : NULL;
        for (int i = 0; i < s->as.switch_stmt.ncases; i++) {
            SwitchCase *sc = &s->as.switch_stmt.cases[i];
            restore_moved(cg, before, n);
            var_scope_push(cg);
            if (ed && sc->nbindings > 0) {
                int vidx = (int)sc->vals[0]->as.int_lit.value;
                for (int k = 0; k < sc->nbindings; k++) {
                    if (!strcmp(sc->bindings[k], "_"))
                        continue;
                    var_redecl_check(cg, sc->bindings[k], sc->line);
                    var_push(cg, sc->bindings[k], ed->v_types[vidx][k]);
                }
            }
            check_block(cg, sc->body);
            var_scope_pop(cg);
            arms_add(cg, &arms, n);
        }
        if (s->as.switch_stmt.def) {
            restore_moved(cg, before, n);
            var_scope_push(cg);
            check_block(cg, s->as.switch_stmt.def);
            var_scope_pop(cg);
            arms_add(cg, &arms, n);
        } else {
            restore_moved(cg, before, n);
            arms_add(cg, &arms, n);
        }
        mv_switch = sw.up;
        if (sw.broken) {
            if (!arms.acc) {
                arms.acc = sw.carry;
            } else {
                for (int i = 0; i < n; i++)
                    arms.acc[i] |= sw.carry[i];
                free(sw.carry);
            }
            arms.live = 1;
        } else {
            free(sw.carry);
        }
        arms_end(cg, &arms, before, n);
        return;
    }
    case ST_WHILE: {
        check_rvalue(cg, s->as.while_stmt.cond);
        LoopBody lb = {s->as.while_stmt.body->stmts,
                       s->as.while_stmt.body->count, NULL};
        check_loop(cg, cg->vars.count, loop_body, &lb);
        return;
    }
    case ST_FOR: {
        check_rvalue(cg, s->as.for_stmt.start);
        check_rvalue(cg, s->as.for_stmt.end);
        int n = cg->vars.count;
        var_scope_push(cg);
        var_push(cg, s->as.for_stmt.name, "int");
        LoopBody lb = {s->as.for_stmt.body->stmts, s->as.for_stmt.body->count,
                       NULL};
        check_loop(cg, n, loop_body, &lb);
        var_scope_pop(cg);
        return;
    }
    case ST_FOR_IN: {
        check_rvalue(cg, s->as.for_in.iter);
        const char *it = infer_type(cg, s->as.for_in.iter);
        int n = cg->vars.count;
        var_scope_push(cg);
        const char *t1, *t2;
        if (for_in_types(it, s->as.for_in.name2 != NULL, &t1, &t2)) {
            var_push(cg, s->as.for_in.name, t1);
            if (t2)
                var_push(cg, s->as.for_in.name2, t2);
        }
        LoopBody lb = {NULL, 0, s->as.for_in.body};
        check_loop(cg, n, loop_body, &lb);
        var_scope_pop(cg);
        return;
    }
    case ST_RETURN:
        if (s->as.ret.value)
            check_rvalue(cg, s->as.ret.value);
        mv_dead = 1;
        return;
    case ST_EXPR:
        check_rvalue(cg, s->as.expr_stmt.expr);
        if (call_never_returns(cg, s->as.expr_stmt.expr))
            mv_dead = 1;
        return;
    case ST_SPAWN:
        check_rvalue(cg, s->as.spawn.call);
        return;
    case ST_DEFER:
        check_rvalue(cg, s->as.defer_stmt.call);
        return;
    case ST_GUARD_LET: {
        check_rvalue(cg, s->as.guard_let.expr);
        if (s->as.guard_let.err_expr)
            check_rvalue(cg, s->as.guard_let.err_expr);
        const char *et = infer_type(cg, s->as.guard_let.expr);
        char *inner = NULL;
        int is_res = 0;
        char *tev = NULL;
        if (is_opt(et))
            inner = opt_inner(et);
        else if (is_result(et)) {
            char *tv;
            result_te(et, &tv, &tev);
            inner = tv;
            is_res = 1;
        }
        if (s->as.guard_let.err_name) {
            int eline = s->as.guard_let.err_line ? s->as.guard_let.err_line
                                                 : s->line;
            if (!is_res) {
                if (!s->as.guard_let.err_expr)
                    cg_error(eline,
                             "else |%s| error binding in guard let requires a "
                             "result[T, E] value (got %s); remove '|%s|' to "
                             "write 'else { ... }'",
                             s->as.guard_let.err_name, et,
                             s->as.guard_let.err_name);
                cg_error(eline,
                         "else let error binding requires a result value");
            }
            var_scope_push(cg);
            var_redecl_check(cg, s->as.guard_let.err_name, eline);
            var_push(cg, s->as.guard_let.err_name, tev);
        }
        /* The else must leave the scope (check_guard_else_leaves), so
         * what it moves is gone only on a path that never reaches the
         * statements after the guard. */
        int gn = cg->vars.count;
        int *gbefore = snap_moved(cg, gn);
        check_block(cg, s->as.guard_let.body);
        restore_moved(cg, gbefore, gn);
        mv_dead = 0;
        if (s->as.guard_let.err_name)
            var_scope_pop(cg);
        if (inner) {
            var_redecl_check(cg, s->as.guard_let.name, s->line);
            var_push(cg, s->as.guard_let.name, inner);
        }
        return;
    }
    case ST_IF_LET: {
        check_rvalue(cg, s->as.if_let.expr);
        if (s->as.if_let.err_expr)
            check_rvalue(cg, s->as.if_let.err_expr);
        const char *et = infer_type(cg, s->as.if_let.expr);
        char *inner = NULL;
        int is_res = 0;
        char *tev = NULL;
        if (is_opt(et))
            inner = opt_inner(et);
        else if (is_result(et)) {
            char *tv;
            result_te(et, &tv, &tev);
            inner = tv;
            is_res = 1;
        }
        int eline = s->as.if_let.err_line ? s->as.if_let.err_line : s->line;
        if (s->as.if_let.err_name && !is_res) {
            if (!s->as.if_let.err_expr)
                cg_error(eline,
                         "else |%s| error binding in if let requires a "
                         "result[T, E] value (got %s); remove '|%s|' to "
                         "write 'else { ... }'",
                         s->as.if_let.err_name, et, s->as.if_let.err_name);
            cg_error(eline, "else let error binding requires a result value");
        }
        /* Same exclusivity as ST_IF: both branches start from the state
         * before the `if let`, and what either moved is moved after it. */
        int n = cg->vars.count;
        int *before = snap_moved(cg, n);
        var_scope_push(cg);
        if (inner) {
            var_redecl_check(cg, s->as.if_let.name, s->line);
            var_push(cg, s->as.if_let.name, inner);
        }
        Arms arms = {0};
        check_block(cg, s->as.if_let.then_blk);
        var_scope_pop(cg);
        arms_add(cg, &arms, n);
        restore_moved(cg, before, n);
        if (s->as.if_let.else_blk) {
            var_scope_push(cg);
            if (s->as.if_let.err_name) {
                var_redecl_check(cg, s->as.if_let.err_name, eline);
                var_push(cg, s->as.if_let.err_name, tev);
            }
            check_block(cg, s->as.if_let.else_blk);
            var_scope_pop(cg);
        }
        arms_add(cg, &arms, n);
        arms_end(cg, &arms, before, n);
        return;
    }
    case ST_UNSAFE:
        check_block(cg, s->as.unsafe_blk.body);
        return;
    case ST_BREAK:
        /* inside a switch, break leaves only the switch: record its
         * moved state into the switch join and mark the path dead */
        if (mv_switch) {
            if (!mv_dead) {
                for (int i = 0; i < mv_switch->n; i++)
                    mv_switch->carry[i] |= cg->vars.items[i].moved;
                mv_switch->broken = 1;
            }
            mv_dead = 1;
            return;
        }
        if (!mv_dead)
            loop_carry(cg);
        mv_dead = 1;
        return;
    case ST_CONTINUE:
        if (!mv_dead)
            loop_carry(cg);
        mv_dead = 1;
        return;
    case ST_STRUCT:
    case ST_ENUM:
    case ST_IMPL:
        return;
    }
}

static void check_stmts(CG *cg, Stmt **stmts, int count) {
    for (int i = 0; i < count; i++)
        check_stmt(cg, stmts[i]);
}

static void check_block(CG *cg, Block *b) {
    var_scope_push(cg);
    check_stmts(cg, b->stmts, b->count);
    var_scope_pop(cg);
}

static void check_fn(CG *cg, Block *body, char **params,
                     const char **param_types, int nparams) {
    var_scope_reset(cg);
    var_scope_push(cg);
    mv_dead = 0;
    mv_loop = NULL;
    mv_switch = NULL;
    for (int i = 0; i < nparams; i++)
        var_push(cg, params[i], param_types[i]);
    check_stmts(cg, body->stmts, body->count);
}

void compute_moves(CG *cg, Package *pkgs, int npkgs, int main_index) {
    FuncCursor fc;
    func_cursor_init(&fc);
    while (func_cursor_next(cg, pkgs, npkgs, &fc, 0)) {
        func_cursor_enter(cg, &fc);
        check_fn(cg, fc.fn->body, fc.fn->params, fc.sig->param_slang,
                 fc.fn->nparams);
        cg->in_function = 0;
    }
    cg->in_function = 1;
    cg->cur_ret = NULL;
    cg->cur_pkg = pkgs[main_index].name;
    check_fn(cg, program_body(&pkgs[main_index]), NULL, NULL, 0);
    cg->in_function = 0;
}

void emit_drop_ty(CG *cg, const char *cexpr, const char *ty, int stack) {
    char *inner;
    TypeWrap w = type_wrap(ty, &inner);
    if (w == TW_OWN) {
        emit_drop_ty(cg, xasprintf("(*(%s))", cexpr), inner, 0);
        if (!stack)
            emit_line(cg, "free((void *)(%s));", cexpr);
        return;
    }
    if (!strcmp(ty, "arena")) {
        emit_line(cg, "sl_arena_free(&(%s));", cexpr);
        return;
    }
    if (!strcmp(ty, "link")) {
        emit_line(cg, "sl_link_free(&(%s));", cexpr);
        return;
    }
    StructDef *sd = struct_find_canon(cg, ty);
    if (!sd || sd->is_gc)
        return;
    const char *acc = struct_access(cg, ty);
    for (int i = 0; i < sd->nfields; i++) {
        char *fexpr = xasprintf("(%s)%s%s", cexpr, acc,
                                sanitize_ident(sd->fields[i]));
        if (type_needs_drop(cg, sd->ftypes[i])) {
            emit_drop_ty(cg, fexpr, sd->ftypes[i], 0);
            continue;
        }
        /* An owned value's RC fields are its own: dropping an `own`
           struct freed its memory but left its str, list and gc-struct
           fields' references behind. */
        if ((type_is_rc_managed(cg, sd->ftypes[i]) ||
             type_is_rc_value(cg, sd->ftypes[i])))
            emit_rc_val_op(cg, fexpr, sd->ftypes[i], 0);
    }
}

void emit_drop_flag(CG *cg, const char *name) {
    VarSym *v = local_of(cg, name);
    if (!v || !v->drop)
        return;
    emit_line(cg, "int %s = 1;", drop_flag(name));
}

/* A local with a drop flag, now declared: its panic-unwind slot. Called
   after the declaration, which some sites emit after the flag. */
void uw_register_drop(CG *cg, const char *name) {
    VarSym *v = local_of(cg, name);
    if (v && v->drop)
        uw_register(cg, v);
}

void emit_drop_overwrite(CG *cg, const char *name) {
    VarSym *v = local_of(cg, name);
    if (!v || !v->drop)
        return;
    emit_line(cg, "if (%s) {", drop_flag(name));
    cg->indent++;
    emit_drop_ty(cg, sanitize_ident(name), v->slang, v->stack);
    cg->indent--;
    emit_line(cg, "}");
}

int type_is_rc_managed(CG *cg, const char *t) {
    if (!t || !t[0]) return 0;
    if (!strcmp(t, "str")) return 1;
    if (struct_type_is_gc(cg, t)) return 1;
    if (is_arr(t) || is_map(t) || !strcmp(t, "bytes")) return 1;
    /* Born shared (runtime/sl_containers.c, sl_drop_chan and friends). */
    if (is_chan(t) || is_mutex(t) || is_join(t)) return 1;
    /* A `gc T` box: an RC block of T's type id, whose table entry drops
       and shares T's fields (emit_tritier_type_table, box_expr). */
    if (!strncmp(t, "gc ", 3)) return 1;
    return 0;
}

/* ---- Heap stores ---------------------------------------------------------
 * The one place that decides what storing an RC-managed value into memory
 * other tasks may reach costs, for every kind of value: an RC pointer (str,
 * a gc struct, a list, a map, bytes) and an RC value (opt[T], result[T, E],
 * a value struct holding RC pointers). Each returns C statements ("" when
 * the type needs none) to splice in front of the store.
 *
 * A store site that wrote this by hand once forgot the RC-value case: the
 * value reached another task on non-atomic counts, a count was lost, and it
 * was freed while in use (the mysql pool's w.c = some(c)). run_tests.sh
 * checks that the share barriers are emitted from nowhere else. */

/* C test that the RC block at `parent` is shared across threads. Spelled
 * with sl_mem.h's sl_hdr rather than the runtime's static sl_hdr_of, which a
 * split --dev build's user units do not see. */
char *rc_parent_shared_test(const char *parent) {
    return xasprintf("(((const sl_hdr *)(const void *)(%s)) - 1)->flags & "
                     "SL_HDR_SHARED", parent);
}

/* The new value's reference, unless `fresh` (the expression already handed
   one over: expr_is_rc_fresh). */
char *rc_store_retain(CG *cg, const char *t, const char *val, int fresh) {
    if (fresh)
        return xstrdup("");
    return rc_val_op_str(cg, val, t, 3);
}

/* Promote the value to shared counts if the container it is stored into
   (`parent`, a heap RC block) is shared already. */
char *rc_store_share(CG *cg, const char *t, const char *parent,
                     const char *val) {
    if (type_is_rc_managed(cg, t))
        return xasprintf("%s((const void *)(%s), (void *)(%s)); ",
                         rc_share_parent_fn(t), parent, val);
    if (type_is_rc_value(cg, t))
        return xasprintf("if (%s) { %s} ", rc_parent_shared_test(parent),
                         rc_val_op_str(cg, val, t, 1));
    return xstrdup("");
}

/* What a store through a pointer of type `t` writes into: a gc struct or a
   `gc T` box is itself the heap block. What a &mut points at is not known
   here; an own box reached through an expression is treated the same way,
   since a shared object may hold it. */
RcSlotKind rc_slot_of_ptr(CG *cg, const char *t) {
    char *inner;
    TypeWrap w = type_wrap(t, &inner);
    if (w == TW_REFMUT || w == TW_OWN)
        return RC_SLOT_REF;
    if (w == TW_GC || (w == TW_NONE && struct_type_is_gc(cg, t)))
        return RC_SLOT_IN;
    return RC_SLOT_LOCAL;
}

/* The heap block a field of `name` (a variable or a dotted path, h.p.q)
   lives in: that of the nearest pointer on the path, looking outwards
   through structs held by value. `h.p.s = v` with p a value struct writes
   into h's block, which other tasks may share; asking only whether p's own
   struct is a gc struct said no, and the value was freed while in use. */
RcSlotKind rc_slot_of_name(CG *cg, const char *name, int line, char **parent) {
    char *left, *right;
    VarSym *v = var_find(cg, name);
    const char *t = infer_ident_name(cg, name, line);
    char *inner;
    TypeWrap w = type_wrap(t, &inner);
    *parent = NULL;
    /* a struct held by value, and an own box, belong to whatever holds
       them */
    if (w == TW_OWN || (w == TW_NONE && !struct_type_is_gc(cg, t))) {
        if (v || !split_dotted(name, &left, &right))
            return RC_SLOT_LOCAL;
        return rc_slot_of_name(cg, left, line, parent);
    }
    if (v && v->stack)
        return RC_SLOT_LOCAL; /* the object itself is on this frame */
    RcSlotKind k = rc_slot_of_ptr(cg, t);
    if (k == RC_SLOT_IN)
        *parent = gen_ident_name(cg, name, line);
    return k;
}

/* The share barrier for a store into the slot at address `slotp`. */
char *rc_slot_share(CG *cg, const char *t, RcSlotKind kind, const char *parent,
                    const char *slotp, const char *val) {
    if (kind == RC_SLOT_IN)
        return rc_store_share(cg, t, parent, val);
    if (kind == RC_SLOT_REF)
        return xasprintf("if (!sl_rc_slot_is_local(%s)) { %s} ", slotp,
                         rc_publish(cg, t, val));
    return xstrdup("");
}

/* Store `val` (its reference already taken) into the slot at address
 * `slotp`, sharing it first if the slot is where other tasks can see
 * (rc_slot_share), and release what the slot held. Both are C expressions
 * without side effects.
 *
 * A slot of a shared object that can be in a cycle is written under the
 * guard (runtime/sl_rc.c), since the collector of shared cycles may be
 * copying the object, and the old value is released after it. That matters
 * for a type that collector looks at, one an ORC visit hands something of
 * to its callback. */
char *rc_slot_store(CG *cg, const char *t, RcSlotKind kind, const char *parent,
                    const char *slotp, const char *val) {
    char *share = rc_slot_share(cg, t, kind, parent, slotp, val);
    if (kind == RC_SLOT_LOCAL || !cg->any_traced ||
        !strstr(rc_val_op_str(cg, "x", t, 2), "cb("))
        return xasprintf("%s%s*(%s) = %s; ", share,
                         rc_store_release_old(cg, t, xasprintf("(*(%s))", slotp)),
                         slotp, val);
    const char *ct = ctype_of(cg, t);
    char *test = kind == RC_SLOT_IN
        ? xasprintf("((((const sl_hdr *)(const void *)(%s)) - 1)->flags & "
                    "(SL_HDR_SHARED | SL_HDR_TRACED)) == "
                    "(SL_HDR_SHARED | SL_HDR_TRACED)", parent)
        : xasprintf("!sl_rc_slot_is_local(_sl_gs)");
    return xasprintf(
        "%s{ %s *_sl_gs = (%s *)(%s); "
        "void *_sl_g = __builtin_expect(%s, 0) ? sl_guard_enter(_sl_gs) : (void *)0; "
        "%s _sl_go = *_sl_gs; *_sl_gs = %s; "
        "if (__builtin_expect(_sl_g != (void *)0, 0)) sl_guard_leave(_sl_g); "
        "%s} ",
        share, ct, ct, slotp, test, ct, val,
        rc_store_release_old(cg, t, "_sl_go"));
}

/* Promote the value unconditionally: it is being handed to another task
   (spawn arguments, chan_send, a select send arm). */
char *rc_publish(CG *cg, const char *t, const char *val) {
    return rc_val_op_str(cg, val, t, 1);
}

/* The overwritten value's reference. */
char *rc_store_release_old(CG *cg, const char *t, const char *old) {
    return rc_val_op_str(cg, old, t, 0);
}

/* ---- Temporaries ----------------------------------------------------------
 * A fresh RC value (expr_is_rc_fresh: a call's result, a concatenation, a
 * list literal) carries a reference nobody else holds. Stored, returned or
 * passed to a slang function, that reference moves with it. Read where
 * nothing takes it over -- an operand of ==, an argument of len() or
 * println(), the base of `f().x` -- it must be released once the reading
 * expression is done, or the value leaks: 219 of 318 tests leaked so under
 * --mem-verify before these were used. A string literal is never RC. */
int rc_is_tmp(CG *cg, Expr *e, const char *t) {
    return e && t &&
           e->kind != EX_STRING && expr_is_rc_fresh(cg, e) &&
           (type_is_rc_managed(cg, t) || type_is_rc_value(cg, t));
}

/* The release of `cname`, the C temp `e`'s value was bound to, if `e` is a
   temporary; else "". */
char *rc_tmp_release(CG *cg, Expr *e, const char *t, const char *cname) {
    if (!rc_is_tmp(cg, e, t))
        return xstrdup("");
    return rc_store_release_old(cg, t, cname);
}

int expr_is_rc_fresh(CG *cg, Expr *e) {
    if (!e) return 0;
    /* retained as it is read (hold.c) */
    if (e->hold) return 1;
    if (!e->c_tmp && hold_base_needed(cg, e)) return 1;
    /* a read out of a temporary is retained before the temporary is
       released (gen_read_of_tmp, expr.c) */
    if (e->kind == EX_FIELD) {
        Expr *b = e->as.field.base;
        char *in;
        if (b->kind == EX_STRING || !expr_is_rc_fresh(cg, b))
            return 0;
        /* read through a reference a call returned: what it points to is
           not a temporary */
        TypeWrap w = type_wrap(infer_type(cg, b), &in);
        return w != TW_REF && w != TW_REFMUT;
    }
    if (e->kind == EX_INDEX)
        return e->as.index.base->kind != EX_STRING &&
               expr_is_rc_fresh(cg, e->as.index.base);
    /* push(xs, v) returns xs itself: as fresh as xs is (a discarded
       push([..], v) used to leak its list) */
    if (e->kind == EX_CALL && e->as.call.name &&
        !strcmp(e->as.call.name, "push"))
        return e->as.call.nargs > 0 && expr_is_rc_fresh(cg, e->as.call.args[0]);
    return e->kind == EX_STRUCTLIT || e->kind == EX_CALL ||
           e->kind == EX_METHOD || e->kind == EX_LIST ||
           e->kind == EX_MAPLIT || e->kind == EX_BYTES ||
           e->kind == EX_SLICE || e->kind == EX_STRING ||
           e->kind == EX_SPAWN || e->kind == EX_SWITCH ||
           (e->kind == EX_BINARY &&
            (!strcmp(e->as.binary.op, "+") || !strcmp(e->as.binary.op, "??")));
}

/* ---- Panic unwinding -------------------------------------------------------
 * A panic in a spawned task, or in a protected call, used to abandon every
 * frame it left without dropping anything: each local those frames owned
 * leaked. Now a function that owns RC locals keeps a frame record
 * (sl_uw_frame, runtime/sl_core.c) the runtime walks on a panic
 * (sl_uw_unwind). Each owned local takes the next slot as it becomes owned;
 * a scope's end lowers the count before its locals are dropped, so a slot
 * is never dropped twice or after its C variable is gone; a return unlinks
 * the frame. gen_function declares the record, sized to the deepest slot,
 * only if something was registered. */
/* The next free slot: above every registered local in scope and every
   temporary open around the code being generated. */
static int uw_next_slot(CG *cg) {
    int d = cg->uw_tmp_top;
    for (int i = 0; i < cg->vars.count; i++)
        if (cg->vars.items[i].uw_idx >= d)
            d = cg->vars.items[i].uw_idx + 1;
    return d;
}

/* The SL_UW_DROP_BASE kind dropping a local of type `ty` (`stack`: an own
   box on the frame, its memory not freed): one generated function per
   (type, stack), emitted with the element table (emit_elem_ops_table). */
static int uw_drop_kind(CG *cg, const char *ty, int stack) {
    for (int i = 0; i < cg->n_uw_drop; i++)
        if (cg->uw_drop_stack[i] == stack && !strcmp(cg->uw_drop_types[i], ty))
            return -16 - i;
    if (cg->n_uw_drop == cg->cap_uw_drop) {
        cg->cap_uw_drop = cg->cap_uw_drop ? cg->cap_uw_drop * 2 : 8;
        cg->uw_drop_types = (char **)xrealloc(cg->uw_drop_types,
                                              (size_t)cg->cap_uw_drop * sizeof(char *));
        cg->uw_drop_stack = (int *)xrealloc(cg->uw_drop_stack,
                                            (size_t)cg->cap_uw_drop * sizeof(int));
    }
    cg->uw_drop_types[cg->n_uw_drop] = xstrdup(ty);
    cg->uw_drop_stack[cg->n_uw_drop] = stack;
    return -16 - cg->n_uw_drop++;
}

void uw_register(CG *cg, VarSym *v) {
    if (!cg->uw_on || !v || v->uw_idx >= 0)
        return;
    int kind;
    const char *size = "0";
    if (v->drop && !v->rc_owned) {
        /* dropped through its drop flag: an own box, an arena, a link */
        kind = uw_drop_kind(cg, v->slang, v->stack);
    } else if (v->rc_owned == 1) {
        kind = 3; /* SL_ELEM_RC: released through sl_release_str */
        size = "(uint32_t)sizeof(void *)";
    } else if (v->rc_owned == 4) {
        kind = elem_trace_flag(cg, v->slang);
        if (kind < CG_SL_ELEM_VAL)
            return;
        size = xasprintf("(uint32_t)sizeof(%s)", ctype_of(cg, v->slang));
    } else if (v->rc_owned == 2) {
        kind = -1; /* SL_UW_STACK_STRUCT */
    } else if (v->rc_owned == 3) {
        kind = -2; /* SL_UW_STACK_ARR */
    } else {
        return;
    }
    int d = uw_next_slot(cg);
    v->uw_idx = d;
    if (d + 1 > cg->uw_max)
        cg->uw_max = d + 1;
    if (d == 0)
        emit_line(cg, "if (!_sl_uw.on) { _sl_uw.prev = SL_SELF()->uw_top; "
                      "SL_SELF()->uw_top = &_sl_uw; _sl_uw.on = 1; }");
    emit_line(cg, "_sl_uws[%d] = (sl_uw_slot){ (void *)&%s, %d, %s }; _sl_uw.n = %d;",
              d, sanitize_ident(v->name), kind, size, d + 1);
}

int uw_tmp_open(CG *cg, StrBuf *prelude, const char *cname, const char *t) {
    if (!cg->uw_on)
        return -1;
    int kind;
    const char *size;
    if (type_is_rc_managed(cg, t)) {
        kind = 3;
        size = "(uint32_t)sizeof(void *)";
    } else if (type_is_rc_value(cg, t)) {
        kind = elem_trace_flag(cg, t);
        if (kind < CG_SL_ELEM_VAL)
            return -1;
        size = xasprintf("(uint32_t)sizeof(%s)", ctype_of(cg, t));
    } else {
        return -1;
    }
    int k = uw_next_slot(cg);
    if (k >= cg->cap_uw_tmp_prev) {
        cg->cap_uw_tmp_prev = k + 16;
        cg->uw_tmp_prev = (int *)xrealloc(cg->uw_tmp_prev,
                                          (size_t)cg->cap_uw_tmp_prev * sizeof(int));
    }
    cg->uw_tmp_prev[k] = cg->uw_tmp_top;
    cg->uw_tmp_top = k + 1;
    if (k + 1 > cg->uw_max)
        cg->uw_max = k + 1;
    if (k == 0)
        sb_append(prelude, "if (!_sl_uw.on) { _sl_uw.prev = SL_SELF()->uw_top; "
                           "SL_SELF()->uw_top = &_sl_uw; _sl_uw.on = 1; } ");
    sb_append(prelude, xasprintf("_sl_uws[%d] = (sl_uw_slot){ (void *)&%s, %d, %s }; "
                                 "_sl_uw.n = %d; ",
                                 k, cname, kind, size, k + 1));
    return k;
}

void uw_tmp_track(CG *cg, StrBuf *prelude, int *first, Expr *e,
                  const char *t, const char *cname) {
    if (!rc_is_tmp(cg, e, t) || cname[0] != '_')
        return;
    int k = uw_tmp_open(cg, prelude, cname, t);
    if (k >= 0 && *first < 0)
        *first = k;
}

char *uw_tmp_close(CG *cg, int first) {
    if (first < 0)
        return xstrdup("");
    /* Back to what it was before the open, not to `first`: that counts the
       locals below the temporary too, so locals registered after their scope
       ended went above it, over slots nothing had written. */
    cg->uw_tmp_top = cg->uw_tmp_prev[first];
    return xasprintf("_sl_uw.n = %d; ", first);
}

/* Before a return: unlink the frame. A marker until the body is done,
   since only then is it known whether the function has a frame at all
   (gen_function). */
void uw_leave(CG *cg) {
    if (cg->uw_on)
        emit_line(cg, "%s", UW_LEAVE_MARK);
}

void emit_scope_drops(CG *cg, int from) {
    int uw_base = -1;
    for (int i = from; i < cg->vars.count; i++)
        if (cg->vars.items[i].uw_idx >= 0 &&
            (uw_base < 0 || cg->vars.items[i].uw_idx < uw_base))
            uw_base = cg->vars.items[i].uw_idx;
    if (uw_base >= 0)
        emit_line(cg, "_sl_uw.n = %d;", uw_base);
    for (int i = cg->vars.count - 1; i >= from; i--) {
        VarSym *v = &cg->vars.items[i];
        if (v->rc_owned == 1) {
            emit_line(cg, "%s((void *)%s);", rc_release_fn(v->slang), sanitize_ident(v->name));
        } else if (v->rc_owned == 2) {
            /* a stack struct: a gc struct, or a `gc T` box's payload */
            StructDef *sd = struct_find_canon(
                cg, !strncmp(v->slang, "gc ", 3) ? v->slang + 3 : v->slang);
            if (sd) {
                char *m = mangle_struct(sd->canonical);
                emit_line(cg, "sl_drop_%s((void *)%s);", m, sanitize_ident(v->name));
            }
        } else if (v->rc_owned == 3) {
            emit_line(cg, "sl_drop_arr((void *)%s);", sanitize_ident(v->name));
        } else if (v->rc_owned == 4) {
            emit_rc_val_op(cg, sanitize_ident(v->name), v->slang, 0);
        }
        if (!v->drop)
            continue;
        emit_line(cg, "if (%s) {", drop_flag(v->name));
        cg->indent++;
        emit_drop_ty(cg, sanitize_ident(v->name), v->slang, v->stack);
        cg->indent--;
        emit_line(cg, "}");
    }
}

/* A moved-out local is not the frame's to drop on a panic: its slot's
   address goes with its drop flag, and comes back with it. */
static void consume_ident(CG *cg, const char *name) {
    VarSym *v = local_of(cg, name);
    if (!v || !v->drop || type_is_copy(cg, v->slang))
        return;
    emit_line(cg, "%s = 0;", drop_flag(name));
    if (v->uw_idx >= 0 && v->drop && !v->rc_owned)
        emit_line(cg, "_sl_uws[%d].addr = NULL;", v->uw_idx);
}

void move_reinit(CG *cg, const char *name) {
    VarSym *v = local_of(cg, name);
    if (!v || !v->drop)
        return;
    emit_line(cg, "%s = 1;", drop_flag(name));
    if (v->uw_idx >= 0 && !v->rc_owned)
        emit_line(cg, "_sl_uws[%d].addr = (void *)&%s;", v->uw_idx,
                  sanitize_ident(v->name));
}

void move_consume(CG *cg, Expr *e) {
    switch (e->kind) {
    case EX_IDENT: {
        char *left, *right;
        if (split_dotted(e->as.ident.name, &left, &right) &&
            !import_try(cg, left))
            return;
        consume_ident(cg, e->as.ident.name);
        return;
    }
    case EX_FIELD:
    case EX_UNARY:
    case EX_INDEX:
    case EX_SLICE:
        return;
    case EX_BINARY:
        move_consume(cg, e->as.binary.lhs);
        move_consume(cg, e->as.binary.rhs);
        return;
    case EX_CAST:
        move_consume(cg, e->as.cast.operand);
        return;
    case EX_LIST:
        for (int i = 0; i < e->as.list.nelems; i++)
            move_consume(cg, e->as.list.elems[i]);
        return;
    case EX_MAPLIT:
        for (int i = 0; i < e->as.maplit.npairs; i++) {
            move_consume(cg, e->as.maplit.keys[i]);
            move_consume(cg, e->as.maplit.vals[i]);
        }
        return;
    case EX_STRUCTLIT:
        for (int i = 0; i < e->as.structlit.nfields; i++)
            move_consume(cg, e->as.structlit.vals[i]);
        return;
    case EX_SPAWN:
        move_consume(cg, e->as.spawn.call);
        return;
    case EX_SWITCH:
        /* The scrutinee is only read (and can never be `own`: only
         * int/bool/str/enum switch); arm values are consumed
         * individually by their own codegen. Nothing to do here. */
        return;
    case EX_CALL: {
        char *left, *right;
        if (split_dotted(e->as.call.name, &left, &right) &&
            !import_try(cg, left) && !method_value_self(cg, e, left))
            consume_ident(cg, left);
        /* `pick(own_thing)(x)`: the call inside the callee consumes its own
         * arguments; skipping it left that drop flag set, so the callee
         * freed the value and the caller freed it again. */
        if (e->as.call.callee)
            move_consume(cg, e->as.call.callee);
        for (int i = 0; i < e->as.call.nargs; i++)
            move_consume(cg, e->as.call.args[i]);
        return;
    }
    case EX_METHOD:
        /* Skipping this would leave an `own` argument's drop flag set: the
         * callee frees its parameter and the caller frees the binding. */
        if (!recv_value_self(cg, e))
            move_consume(cg, e->as.method.recv);
        for (int i = 0; i < e->as.method.nargs; i++)
            move_consume(cg, e->as.method.args[i]);
        return;
    default:
        return;
    }
}
