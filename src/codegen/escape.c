#include "internal.h"
#include "../diag.h"

#include <string.h>

typedef struct {
    const char *name;
    Stmt *let;       /* non-NULL for local allocation candidates */
    int param_idx;   /* >= 0 during parameter summary passes, else -1 */
    int arena_ok;    /* 1 if candidate can safely downgrade to ESC_ARENA */
} EscCand;

typedef struct {
    EscCand *cands;
    int ncand;
    int cap;
    int summarize_params;
    uint64_t param_no_escape;
    uint64_t param_no_retain;
    int fn_has_arena;
} Esc;

static void esc_push(Esc *esc, const char *name, Stmt *let, int param_idx,
                     int arena_ok) {
    if (esc->ncand == esc->cap) {
        esc->cap = esc->cap ? esc->cap * 2 : 8;
        esc->cands =
            (EscCand *)xrealloc(esc->cands, (size_t)esc->cap * sizeof(EscCand));
    }
    esc->cands[esc->ncand].name = name;
    esc->cands[esc->ncand].let = let;
    esc->cands[esc->ncand].param_idx = param_idx;
    esc->cands[esc->ncand].arena_ok = arena_ok;
    esc->ncand++;
}

static void mark_escape(Esc *esc, const char *name) {
    for (int i = esc->ncand - 1; i >= 0; i--) {
        if (strcmp(esc->cands[i].name, name))
            continue;
        if (esc->cands[i].param_idx >= 0) {
            if (esc->cands[i].param_idx < 64) {
                uint64_t bit = 1ULL << esc->cands[i].param_idx;
                esc->param_no_escape &= ~bit;
                esc->param_no_retain &= ~bit;
            }
            return;
        }
        if (esc->cands[i].let) {
            esc->cands[i].let->as.let.stack = 0;
            esc->cands[i].let->as.let.esc_tier = ESC_HEAP;
        }
        return;
    }
}

/* `name`, a candidate, is handed to something that may grow it. */
static void mark_may_grow(Esc *esc, const char *name) {
    for (int i = esc->ncand - 1; i >= 0; i--) {
        if (strcmp(esc->cands[i].name, name))
            continue;
        if (esc->cands[i].let)
            esc->cands[i].let->as.let.may_grow = 1;
        return;
    }
}

static void downgrade_arena(Esc *esc, const char *name) {
    for (int i = esc->ncand - 1; i >= 0; i--) {
        if (strcmp(esc->cands[i].name, name))
            continue;
        if (esc->cands[i].param_idx >= 0) {
            if (esc->cands[i].param_idx < 64) {
                uint64_t bit = 1ULL << esc->cands[i].param_idx;
                esc->param_no_retain &= ~bit;
            }
            return;
        }
        Stmt *let = esc->cands[i].let;
        if (let && let->as.let.esc_tier == ESC_NONE) {
            let->as.let.stack = 0;
            if (esc->cands[i].arena_ok) {
                let->as.let.esc_tier = ESC_ARENA;
            } else {
                let->as.let.esc_tier = ESC_HEAP;
            }
        }
        return;
    }
}

static int cand_is_active(const EscCand *c) {
    return c->let != NULL || c->param_idx >= 0;
}

static int ident_is(const char *ident, const char *name) {
    return !strcmp(ident, name);
}

static int ident_field_of(const char *ident, const char *name) {
    size_t n = strlen(name);
    return !strncmp(ident, name, n) && ident[n] == '.';
}

static int ptr_result(Expr *e, const char *name) {
    if (e->kind == EX_IDENT)
        return ident_is(e->as.ident.name, name);
    if (e->kind == EX_CAST)
        return ptr_result(e->as.cast.operand, name);
    return 0;
}

static int operand_of_name(Expr *e, const char *name) {
    if (e->kind == EX_IDENT)
        return ident_is(e->as.ident.name, name) ||
               ident_field_of(e->as.ident.name, name);
    if (e->kind == EX_FIELD)
        return operand_of_name(e->as.field.base, name);
    return 0;
}

static int method_value_self(CG *cg, Expr *call, const char *name, int line) {
    char *left, *right;
    if (!split_dotted(call->as.call.name, &left, &right))
        return 0;
    if (import_try(cg, left))
        return 0;
    if (strcmp(left, name))
        return 0;
    const char *recv_t = infer_ident_name(cg, left, line);
    if (type_is_arena(recv_t) || type_is_link(recv_t) || type_is_trip(recv_t))
        return 1;
    StructDef *sd = struct_of_type(cg, recv_t);
    if (!sd)
        return 0;
    FuncSig *sig = method_find(cg, sd, right, line);
    if (!sig || sig->nparams < 1)
        return 0;
    const char *self_t = sig->param_slang[0];
    char *inner;
    if (type_wrap(self_t, &inner) != TW_NONE)
        return 0;
    if (struct_type_is_gc(cg, self_t))
        return 0;
    return 1;
}

/* For an EX_METHOD: is `self` passed as a plain value -- a non-gc struct,
 * not a reference -- so nothing of the receiver outlives the call? */
static int method_recv_by_value(CG *cg, Expr *call) {
    const char *recv_t = infer_type(cg, call->as.method.recv);
    StructDef *sd = struct_of_type(cg, recv_t);
    if (!sd)
        return 0;
    FuncSig *sig = method_find(cg, sd, call->as.method.name, call->line);
    if (!sig || sig->nparams < 1)
        return 0;
    const char *self_t = sig->param_slang[0];
    char *inner;
    if (type_wrap(self_t, &inner) != TW_NONE)
        return 0;
    return !struct_type_is_gc(cg, self_t);
}

static int is_non_escaping_builtin(const char *name, int arg_idx) {
    if (!strcmp(name, "print") || !strcmp(name, "println") ||
        !strcmp(name, "len") || !strcmp(name, "cap") ||
        !strcmp(name, "assert"))
        return 1;
    if (!strcmp(name, "push") && arg_idx == 0)
        return 1;
    return 0;
}

static void scan_expr(CG *cg, Esc *esc, Expr *e, const char *name);

static void scan_expr_any(CG *cg, Esc *esc, Expr *e) {
    for (int i = esc->ncand - 1; i >= 0; i--) {
        if (cand_is_active(&esc->cands[i]))
            scan_expr(cg, esc, e, esc->cands[i].name);
    }
}

static void scan_expr(CG *cg, Esc *esc, Expr *e, const char *name) {
    switch (e->kind) {
    case EX_INT:
    case EX_FLOAT:
    case EX_STRING:
    case EX_BYTES:
    case EX_BOOL:
        return;
    case EX_IDENT:
        return;
    case EX_UNARY:
        if ((!strcmp(e->as.unary.op, "&") || !strcmp(e->as.unary.op, "&mut")) &&
            operand_of_name(e->as.unary.operand, name))
            mark_escape(esc, name);
        else
            scan_expr(cg, esc, e->as.unary.operand, name);
        return;
    case EX_BINARY:
        scan_expr(cg, esc, e->as.binary.lhs, name);
        scan_expr(cg, esc, e->as.binary.rhs, name);
        return;
    case EX_CAST:
        scan_expr(cg, esc, e->as.cast.operand, name);
        return;
    case EX_INDEX:
        scan_expr(cg, esc, e->as.index.base, name);
        scan_expr(cg, esc, e->as.index.index, name);
        return;
    case EX_SLICE:
        scan_expr(cg, esc, e->as.slice.base, name);
        if (e->as.slice.start)
            scan_expr(cg, esc, e->as.slice.start, name);
        if (e->as.slice.end)
            scan_expr(cg, esc, e->as.slice.end, name);
        return;
    case EX_FIELD:
        scan_expr(cg, esc, e->as.field.base, name);
        return;
    case EX_LIST:
        for (int i = 0; i < e->as.list.nelems; i++) {
            if (ptr_result(e->as.list.elems[i], name))
                mark_escape(esc, name);
            scan_expr(cg, esc, e->as.list.elems[i], name);
        }
        return;
    case EX_MAPLIT:
        for (int i = 0; i < e->as.maplit.npairs; i++) {
            if (ptr_result(e->as.maplit.keys[i], name) ||
                ptr_result(e->as.maplit.vals[i], name))
                mark_escape(esc, name);
            scan_expr(cg, esc, e->as.maplit.keys[i], name);
            scan_expr(cg, esc, e->as.maplit.vals[i], name);
        }
        return;
    case EX_STRUCTLIT:
        for (int i = 0; i < e->as.structlit.nfields; i++) {
            if (ptr_result(e->as.structlit.vals[i], name))
                mark_escape(esc, name);
            scan_expr(cg, esc, e->as.structlit.vals[i], name);
        }
        return;
    case EX_SPAWN:
        /* Like ST_SPAWN: an argument goes to another task, which may
           outlive this frame. Scanned only as a call, a value spawned
           from an expression (push(js, spawn worker(h))) stayed on the
           stack; sharing and retaining it wrote a header into the
           neighbouring stack slot, and the workers read a frame that
           was not theirs. */
        scan_expr(cg, esc, e->as.spawn.call, name);
        for (int i = 0; i < e->as.spawn.call->as.call.nargs; i++)
            if (ptr_result(e->as.spawn.call->as.call.args[i], name))
                mark_escape(esc, name);
        return;
    case EX_SWITCH:
        scan_expr(cg, esc, e->as.switch_expr.scrut, name);
        for (int i = 0; i < e->as.switch_expr.ncases; i++) {
            SwitchExprCase *sc = &e->as.switch_expr.cases[i];
            for (int j = 0; j < sc->nvals; j++)
                scan_expr(cg, esc, sc->vals[j], name);
            int shadowed = 0;
            for (int k = 0; k < sc->nbindings; k++) {
                if (!strcmp(sc->bindings[k], name)) {
                    shadowed = 1;
                    break;
                }
            }
            if (shadowed)
                continue;
            if (ptr_result(sc->value, name))
                mark_escape(esc, name);
            scan_expr(cg, esc, sc->value, name);
        }
        if (e->as.switch_expr.def) {
            if (ptr_result(e->as.switch_expr.def, name))
                mark_escape(esc, name);
            scan_expr(cg, esc, e->as.switch_expr.def, name);
        }
        return;
    case EX_CALL: {
        const char *cname = e->as.call.name;
        int value_self = cname ? method_value_self(cg, e, name, e->line) : 0;
        FuncSig *csig = NULL;
        int is_dotted_method = 0;
        char *left = NULL, *right = NULL;
        if (!e->as.call.callee && cname) {
            if (split_dotted(cname, &left, &right) && !import_try(cg, left))
                is_dotted_method = 1;
            if (e->as.call.gsig)
                csig = (FuncSig *)e->as.call.gsig;
            else
                csig = user_fn_of_call(cg, e);
            if (csig && csig->is_extern)
                csig = NULL;
        }
        if (is_dotted_method && ident_is(left, name) && !value_self) {
            if (csig && (csig->param_no_escape & 1ULL)) {
                if (!(csig->param_no_retain & 1ULL))
                    downgrade_arena(esc, name);
            } else {
                mark_escape(esc, name);
            }
        }
        if (e->as.call.callee)
            scan_expr(cg, esc, e->as.call.callee, name);
        int arg_offset = is_dotted_method ? 1 : 0;
        for (int i = 0; i < e->as.call.nargs; i++) {
            if (ptr_result(e->as.call.args[i], name)) {
                int pidx = i + arg_offset;
                if (!(cname && is_non_escaping_builtin(cname, i) &&
                      strcmp(cname, "push")))
                    mark_may_grow(esc, name);
                if (cname && is_non_escaping_builtin(cname, i)) {
                    /* non-escaping, non-retaining builtin */
                } else if (csig && pidx < 64 &&
                           (csig->param_no_escape & (1ULL << pidx))) {
                    if (!(csig->param_no_retain & (1ULL << pidx)))
                        downgrade_arena(esc, name);
                } else {
                    mark_escape(esc, name);
                }
            }
            scan_expr(cg, esc, e->as.call.args[i], name);
        }
        return;
    }
    case EX_METHOD: {
        const char *rt = infer_type(cg, e->as.method.recv);
        FuncSig *msig = method_of_call_type(cg, rt, e->as.method.name);
        if (msig && msig->is_extern)
            msig = NULL;
        if (operand_of_name(e->as.method.recv, name) &&
            !method_recv_by_value(cg, e)) {
            if (msig && (msig->param_no_escape & 1ULL)) {
                if (!(msig->param_no_retain & 1ULL))
                    downgrade_arena(esc, name);
            } else {
                mark_escape(esc, name);
            }
        }
        scan_expr(cg, esc, e->as.method.recv, name);
        for (int i = 0; i < e->as.method.nargs; i++) {
            if (ptr_result(e->as.method.args[i], name)) {
                int pidx = i + 1;
                if (msig && pidx < 64 &&
                    (msig->param_no_escape & (1ULL << pidx))) {
                    if (!(msig->param_no_retain & (1ULL << pidx)))
                        downgrade_arena(esc, name);
                } else {
                    mark_escape(esc, name);
                }
            }
            scan_expr(cg, esc, e->as.method.args[i], name);
        }
        return;
    }
    }
}

static int list_elem_stack_ok(CG *cg, const char *t) {
    if (!is_arr(t))
        return 0;
    char *elem = arr_elem(t);
    if (type_is_rc_managed(cg, elem))
        return 0;
    StructDef *sd = struct_find_canon(cg, elem);
    if (sd && struct_has_rc_fields(cg, sd))
        return 0;
    if (is_opt(elem) || is_result(elem) || is_tagged_enum(cg, elem))
        return 0;
    return 1;
}

static int let_allocates(CG *cg, Stmt *s, const char *t, const char *it,
                         int *arena_ok, int *prefer_arena) {
    *arena_ok = 0;
    *prefer_arena = 0;
    char *inner;
    TypeWrap w = type_wrap(t, &inner);
    if (w == TW_OWN || w == TW_GC) {
        char *ii;
        return type_wrap(it, &ii) != w;
    }
    if (struct_type_is_gc(cg, t) && s->as.let.init->kind == EX_STRUCTLIT) {
        *arena_ok = 1;
        StructDef *sd = struct_find_canon(cg, t);
        if (sd && sd->nfields > 16)
            *prefer_arena = 1;
        return 1;
    }
    if (s->as.let.init->kind == EX_LIST &&
        s->as.let.init->as.list.nelems >= 1 &&
        s->as.let.init->as.list.nelems <= 16 &&
        list_elem_stack_ok(cg, t)) {
        return 1;
    }
    return 0;
}

static const char *escape_let_type(CG *cg, Stmt *s) {
    const char *ann = s->as.let.type_ann;
    if (ann)
        ann = canon_type(cg, ann, s->line);
    Expr *init = s->as.let.init;
    if (init->kind == EX_LIST && init->as.list.nelems == 0)
        return ann;
    if (init->kind == EX_MAPLIT && init->as.maplit.npairs == 0)
        return ann;
    const char *saved = expect_push(cg, ann);
    const char *it = infer_type(cg, init);
    cg->expect = saved;
    return ann ? ann : it;
}

static void walk_block(CG *cg, Esc *esc, Block *b);

static void walk_stmt(CG *cg, Esc *esc, Stmt *s) {
    if (s->file)
        diag_file = s->file;
    switch (s->kind) {
    case ST_LET: {
        scan_expr_any(cg, esc, s->as.let.init);
        for (int i = esc->ncand - 1; i >= 0; i--) {
            if (!cand_is_active(&esc->cands[i]))
                continue;
            if (ptr_result(s->as.let.init, esc->cands[i].name))
                mark_escape(esc, esc->cands[i].name);
        }
        const char *t = escape_let_type(cg, s);
        const char *it = NULL;
        Expr *init = s->as.let.init;
        if (!((init->kind == EX_LIST && init->as.list.nelems == 0) ||
              (init->kind == EX_MAPLIT && init->as.maplit.npairs == 0))) {
            const char *saved = expect_push(cg, t);
            it = infer_type(cg, init);
            cg->expect = saved;
        }
        esc_push(esc, s->as.let.name, NULL, -1, 0);
        if (!esc->summarize_params && t && it) {
            int arena_ok = 0, prefer_arena = 0;
            if (let_allocates(cg, s, t, it, &arena_ok, &prefer_arena)) {
                if (prefer_arena) {
                    s->as.let.stack = 0;
                    s->as.let.esc_tier = ESC_ARENA;
                } else {
                    s->as.let.stack = 1;
                    s->as.let.esc_tier = ESC_NONE;
                }
                s->as.let.may_grow = 0;
                esc_push(esc, s->as.let.name, s, -1, arena_ok);
            }
        }
        var_redecl_check(cg, s->as.let.name, s->line);
        var_push(cg, s->as.let.name, t);
        return;
    }
    case ST_ASSIGN:
        scan_expr_any(cg, esc, s->as.assign.target);
        scan_expr_any(cg, esc, s->as.assign.value);
        for (int i = esc->ncand - 1; i >= 0; i--) {
            if (!cand_is_active(&esc->cands[i]))
                continue;
            if (ptr_result(s->as.assign.value, esc->cands[i].name))
                mark_escape(esc, esc->cands[i].name);
            if (esc->cands[i].let &&
                s->as.assign.target->kind == EX_IDENT &&
                ident_is(s->as.assign.target->as.ident.name,
                         esc->cands[i].name))
                mark_escape(esc, esc->cands[i].name);
        }
        return;
    case ST_IF:
        scan_expr_any(cg, esc, s->as.if_stmt.cond);
        walk_block(cg, esc, s->as.if_stmt.then_blk);
        if (s->as.if_stmt.else_blk)
            walk_block(cg, esc, s->as.if_stmt.else_blk);
        return;
    case ST_SELECT: {
        int i;
        for (i = 0; i < s->as.select_stmt.ncases; i++) {
            SelectCase *sc = &s->as.select_stmt.cases[i];
            if (sc->guard)
                scan_expr_any(cg, esc, sc->guard);
            if (sc->ch)
                scan_expr_any(cg, esc, sc->ch);
            if (!sc->val)
                continue;
            /* A send arm hands its value to whichever task receives it,
             * exactly as chan_send does: a struct built on this frame
             * would reach the receiver as a pointer into a dead stack
             * (zokor's WebSocket close crashed the writer on macOS). */
            if (sc->is_send) {
                for (int k = esc->ncand - 1; k >= 0; k--) {
                    if (cand_is_active(&esc->cands[k]) &&
                        ptr_result(sc->val, esc->cands[k].name))
                        mark_escape(esc, esc->cands[k].name);
                }
            }
            scan_expr_any(cg, esc, sc->val);
        }
        for (i = 0; i < s->as.select_stmt.ncases; i++) {
            SelectCase *sc = &s->as.select_stmt.cases[i];
            var_scope_push(cg);
            if (sc->bind) {
                const char *ct = infer_type(cg, sc->ch);
                char *ot = xasprintf("opt[%s]", chan_elem(ct));
                esc_push(esc, sc->bind, NULL, -1, 0);
                var_redecl_check(cg, sc->bind, sc->line);
                var_push(cg, sc->bind, ot);
            }
            walk_block(cg, esc, sc->body);
            var_scope_pop(cg);
        }
        if (s->as.select_stmt.def)
            walk_block(cg, esc, s->as.select_stmt.def);
        return;
    }
    case ST_WHILE:
        scan_expr_any(cg, esc, s->as.while_stmt.cond);
        walk_block(cg, esc, s->as.while_stmt.body);
        return;
    case ST_FOR:
        scan_expr_any(cg, esc, s->as.for_stmt.start);
        scan_expr_any(cg, esc, s->as.for_stmt.end);
        {
            int mark = esc->ncand;
            var_scope_push(cg);
            esc_push(esc, s->as.for_stmt.name, NULL, -1, 0);
            var_push(cg, s->as.for_stmt.name, "int");
            walk_block(cg, esc, s->as.for_stmt.body);
            var_scope_pop(cg);
            esc->ncand = mark;
        }
        return;
    case ST_FOR_IN:
        scan_expr_any(cg, esc, s->as.for_in.iter);
        {
            const char *it = infer_type(cg, s->as.for_in.iter);
            int mark = esc->ncand;
            var_scope_push(cg);
            const char *t1, *t2;
            if (for_in_types(it, s->as.for_in.name2 != NULL, &t1, &t2)) {
                esc_push(esc, s->as.for_in.name, NULL, -1, 0);
                var_push(cg, s->as.for_in.name, t1);
                if (t2) {
                    esc_push(esc, s->as.for_in.name2, NULL, -1, 0);
                    var_push(cg, s->as.for_in.name2, t2);
                }
            }
            walk_block(cg, esc, s->as.for_in.body);
            var_scope_pop(cg);
            esc->ncand = mark;
        }
        return;
    case ST_RETURN:
        if (s->as.ret.value) {
            scan_expr_any(cg, esc, s->as.ret.value);
            for (int i = esc->ncand - 1; i >= 0; i--) {
                if (!cand_is_active(&esc->cands[i]))
                    continue;
                if (ptr_result(s->as.ret.value, esc->cands[i].name))
                    mark_escape(esc, esc->cands[i].name);
            }
        }
        return;
    case ST_EXPR:
        scan_expr_any(cg, esc, s->as.expr_stmt.expr);
        return;
    case ST_SWITCH: {
        scan_expr_any(cg, esc, s->as.switch_stmt.scrut);
        const char *st = infer_type(cg, s->as.switch_stmt.scrut);
        EnumDef *ed = is_tagged_enum(cg, st) ? enum_find_canon(cg, st) : NULL;
        for (int i = 0; i < s->as.switch_stmt.ncases; i++) {
            SwitchCase *sc = &s->as.switch_stmt.cases[i];
            for (int j = 0; j < sc->nvals; j++)
                scan_expr_any(cg, esc, sc->vals[j]);
            int pushed = 0;
            int mark = esc->ncand;
            if (ed && sc->nbindings > 0) {
                var_scope_push(cg);
                pushed = 1;
                int vidx = (int)sc->vals[0]->as.int_lit.value;
                for (int k = 0; k < sc->nbindings; k++) {
                    if (!strcmp(sc->bindings[k], "_"))
                        continue;
                    const char *bt = ed->v_types[vidx][k];
                    esc_push(esc, sc->bindings[k], NULL, -1, 0);
                    var_redecl_check(cg, sc->bindings[k], sc->line);
                    var_push(cg, sc->bindings[k], bt);
                }
            }
            walk_block(cg, esc, sc->body);
            if (pushed) {
                var_scope_pop(cg);
                esc->ncand = mark;
            }
        }
        if (s->as.switch_stmt.def)
            walk_block(cg, esc, s->as.switch_stmt.def);
        return;
    }
    case ST_SPAWN:
        scan_expr_any(cg, esc, s->as.spawn.call);
        for (int i = 0; i < s->as.spawn.call->as.call.nargs; i++) {
            for (int c = esc->ncand - 1; c >= 0; c--) {
                if (!cand_is_active(&esc->cands[c]))
                    continue;
                if (ptr_result(s->as.spawn.call->as.call.args[i],
                               esc->cands[c].name))
                    mark_escape(esc, esc->cands[c].name);
            }
        }
        return;
    case ST_GUARD_LET: {
        scan_expr_any(cg, esc, s->as.guard_let.expr);
        if (s->as.guard_let.err_expr)
            scan_expr_any(cg, esc, s->as.guard_let.err_expr);
        const char *et = infer_type(cg, s->as.guard_let.expr);
        char *inner = NULL;
        char *tev = NULL;
        if (is_opt(et))
            inner = opt_inner(et);
        else if (is_result(et)) {
            char *tv;
            result_te(et, &tv, &tev);
            inner = tv;
        }
        if (s->as.guard_let.err_name && tev) {
            int eline = s->as.guard_let.err_line ? s->as.guard_let.err_line
                                                 : s->line;
            var_scope_push(cg);
            esc_push(esc, s->as.guard_let.err_name, NULL, -1, 0);
            var_redecl_check(cg, s->as.guard_let.err_name, eline);
            var_push(cg, s->as.guard_let.err_name, tev);
        }
        walk_block(cg, esc, s->as.guard_let.body);
        if (s->as.guard_let.err_name && tev)
            var_scope_pop(cg);
        if (inner) {
            esc_push(esc, s->as.guard_let.name, NULL, -1, 0);
            var_redecl_check(cg, s->as.guard_let.name, s->line);
            var_push(cg, s->as.guard_let.name, inner);
        }
        return;
    }
    case ST_IF_LET: {
        scan_expr_any(cg, esc, s->as.if_let.expr);
        if (s->as.if_let.err_expr)
            scan_expr_any(cg, esc, s->as.if_let.err_expr);
        const char *et = infer_type(cg, s->as.if_let.expr);
        char *inner = NULL;
        char *tev = NULL;
        if (is_opt(et))
            inner = opt_inner(et);
        else if (is_result(et)) {
            char *tv;
            result_te(et, &tv, &tev);
            inner = tv;
        }
        /* each binding is visible in its own branch only */
        int mark = esc->ncand;
        var_scope_push(cg);
        if (inner) {
            esc_push(esc, s->as.if_let.name, NULL, -1, 0);
            var_redecl_check(cg, s->as.if_let.name, s->line);
            var_push(cg, s->as.if_let.name, inner);
        }
        walk_block(cg, esc, s->as.if_let.then_blk);
        var_scope_pop(cg);
        esc->ncand = mark;
        if (s->as.if_let.else_blk) {
            var_scope_push(cg);
            if (s->as.if_let.err_name && tev) {
                int eline = s->as.if_let.err_line ? s->as.if_let.err_line
                                                  : s->line;
                esc_push(esc, s->as.if_let.err_name, NULL, -1, 0);
                var_redecl_check(cg, s->as.if_let.err_name, eline);
                var_push(cg, s->as.if_let.err_name, tev);
            }
            walk_block(cg, esc, s->as.if_let.else_blk);
            var_scope_pop(cg);
            esc->ncand = mark;
        }
        return;
    }
    case ST_DEFER:
        scan_expr_any(cg, esc, s->as.defer_stmt.call);
        /* A deferred call runs at function exit, after any inner block's
         * stack frame / loop iteration arena has ended: any candidate
         * referenced by a deferred call must live on the Tier 3 heap. */
        if (s->as.defer_stmt.call->kind == EX_CALL) {
            Expr *c = s->as.defer_stmt.call;
            char *dl = NULL, *dr = NULL;
            if (c->as.call.name && split_dotted(c->as.call.name, &dl, &dr) &&
                !import_try(cg, dl))
                mark_escape(esc, dl);
            for (int i = 0; i < c->as.call.nargs; i++) {
                for (int k = esc->ncand - 1; k >= 0; k--) {
                    if (cand_is_active(&esc->cands[k]) &&
                        ptr_result(c->as.call.args[i], esc->cands[k].name))
                        mark_escape(esc, esc->cands[k].name);
                }
            }
        } else if (s->as.defer_stmt.call->kind == EX_METHOD) {
            Expr *m = s->as.defer_stmt.call;
            for (int k = esc->ncand - 1; k >= 0; k--) {
                if (!cand_is_active(&esc->cands[k]))
                    continue;
                if (operand_of_name(m->as.method.recv, esc->cands[k].name))
                    mark_escape(esc, esc->cands[k].name);
                for (int i = 0; i < m->as.method.nargs; i++) {
                    if (ptr_result(m->as.method.args[i], esc->cands[k].name))
                        mark_escape(esc, esc->cands[k].name);
                }
            }
        }
        return;
    case ST_UNSAFE:
        walk_block(cg, esc, s->as.unsafe_blk.body);
        return;
    case ST_BREAK:
    case ST_CONTINUE:
    case ST_STRUCT:
    case ST_ENUM:
    case ST_IMPL:
        return;
    }
}

static void walk_block(CG *cg, Esc *esc, Block *b) {
    int mark = esc->ncand;
    var_scope_push(cg);
    for (int i = 0; i < b->count; i++)
        walk_stmt(cg, esc, b->stmts[i]);
    var_scope_pop(cg);
    esc->ncand = mark;
}

static int block_has_arena_let(Block *b);

static int stmt_has_arena_let(Stmt *s) {
    if (!s) return 0;
    switch (s->kind) {
    case ST_LET:
        return s->as.let.esc_tier == ESC_ARENA;
    case ST_IF:
        return block_has_arena_let(s->as.if_stmt.then_blk) ||
               block_has_arena_let(s->as.if_stmt.else_blk);
    case ST_WHILE:
        return block_has_arena_let(s->as.while_stmt.body);
    case ST_FOR:
        return block_has_arena_let(s->as.for_stmt.body);
    case ST_FOR_IN:
        return block_has_arena_let(s->as.for_in.body);
    case ST_GUARD_LET:
        return block_has_arena_let(s->as.guard_let.body);
    case ST_IF_LET:
        return block_has_arena_let(s->as.if_let.then_blk) ||
               block_has_arena_let(s->as.if_let.else_blk);
    case ST_UNSAFE:
        return block_has_arena_let(s->as.unsafe_blk.body);
    case ST_SWITCH:
        for (int i = 0; i < s->as.switch_stmt.ncases; i++)
            if (block_has_arena_let(s->as.switch_stmt.cases[i].body))
                return 1;
        return block_has_arena_let(s->as.switch_stmt.def);
    case ST_SELECT:
        for (int i = 0; i < s->as.select_stmt.ncases; i++)
            if (block_has_arena_let(s->as.select_stmt.cases[i].body))
                return 1;
        return block_has_arena_let(s->as.select_stmt.def);
    default:
        return 0;
    }
}

static int block_has_arena_let(Block *b) {
    if (!b) return 0;
    for (int i = 0; i < b->count; i++)
        if (stmt_has_arena_let(b->stmts[i]))
            return 1;
    return 0;
}

static void walk_fn(CG *cg, Esc *esc, Block *body, char **params,
                    const char **param_types, int nparams) {
    esc->ncand = 0;
    uint64_t init_mask = 0;
    if (esc->summarize_params) {
        int cap = nparams < 64 ? nparams : 64;
        init_mask = cap == 64 ? ~0ULL : ((1ULL << cap) - 1ULL);
    }
    esc->param_no_escape = init_mask;
    esc->param_no_retain = init_mask;
    var_scope_reset(cg);
    var_scope_push(cg);
    for (int i = 0; i < nparams; i++) {
        int pidx = (esc->summarize_params && i < 64) ? i : -1;
        if (pidx >= 0 && param_types[i]) {
            char *inner = NULL;
            TypeWrap pw = type_wrap(param_types[i], &inner);
            /* An `own T` parameter takes ownership and frees the argument
             * at callee exit; it can never accept a Tier 1 stack pointer. */
            if (pw == TW_OWN) {
                uint64_t bit = 1ULL << pidx;
                esc->param_no_escape &= ~bit;
                esc->param_no_retain &= ~bit;
                pidx = -1;
            }
        }
        esc_push(esc, params[i], NULL, pidx, 0);
        var_push(cg, params[i], param_types[i]);
    }
    for (int i = 0; i < body->count; i++)
        walk_stmt(cg, esc, body->stmts[i]);
}

void compute_escape(CG *cg, Package *pkgs, int npkgs, int main_index) {
    Esc esc;
    memset(&esc, 0, sizeof(esc));
    /* Passes 1-2: monotonically sound interprocedural parameter escape summary.
     * Starts from 0 (conservative) and only sets bits proven non-escaping. */
    esc.summarize_params = 1;
    for (int pass = 0; pass < 2; pass++) {
        FuncCursor fc;
        func_cursor_init(&fc);
        while (func_cursor_next(cg, pkgs, npkgs, &fc, 0)) {
            func_cursor_enter(cg, &fc);
            walk_fn(cg, &esc, fc.fn->body, fc.fn->params, fc.sig->param_slang,
                    fc.fn->nparams);
            fc.sig->param_no_escape = esc.param_no_escape;
            fc.sig->param_no_retain = esc.param_no_retain;
            cg->in_function = 0;
        }
    }
    /* Pass 3: classify every local allocation into ESC_NONE / ESC_ARENA / ESC_HEAP. */
    esc.summarize_params = 0;
    FuncCursor fc;
    func_cursor_init(&fc);
    while (func_cursor_next(cg, pkgs, npkgs, &fc, 0)) {
        func_cursor_enter(cg, &fc);
        walk_fn(cg, &esc, fc.fn->body, fc.fn->params, fc.sig->param_slang,
                fc.fn->nparams);
        fc.sig->has_arena_allocs = block_has_arena_let(fc.fn->body);
        cg->in_function = 0;
    }
    cg->in_function = 1;
    cg->cur_ret = NULL;
    cg->cur_pkg = pkgs[main_index].name;
    walk_fn(cg, &esc, pkgs[main_index].prog->main_body, NULL, NULL, 0);
    cg->in_function = 0;
}
