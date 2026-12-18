/* Split out of the original monolithic codegen.c -- see
 * internal.h for the shared CG state and cross-file API. */

#include "internal.h"
#include "liveness.h"

#include <string.h>

char *gen_ident_name(CG *cg, const char *name, int line) {
    VarSym *v = var_find(cg, name);
    if (v)
        return sanitize_ident(name);
    char *left, *right;
    if (split_dotted(name, &left, &right)) {
        const char *pkg = import_try(cg, left);
        if (pkg) {
            GlobSym *g = glob_find(cg, pkg, right);
            if (!g) {
                FuncSig *fs = sig_find_in(cg, pkg, right);
                if (fs && fs->is_pub && !fs->method_of)
                    return fs->is_extern ? xasprintf("sl_x_%s", fs->name)
                                         : mangle_func(fs->pkg, fs->name);
                if (!strcmp(pkg, "proc")) {
                    if (!strcmp(right, "SPAWN_GROUP"))
                        return xasprintf("%lldLL", 1LL);
                    if (!strcmp(right, "SPAWN_NULL_STDIN"))
                        return xasprintf("%lldLL", 2LL);
                }
                if (!strcmp(pkg, "math") && is_native_pkg(cg, pkg)) {
                    const MathConst *mc = math_const_find(right);
                    if (mc)
                        return xstrdup(mc->c);
                }
            }
            if (!g || !g->is_pub)
                cg_error(line,
                         "variable '%s' is not accessible from package "
                         "'%s'",
                         right, pkg);
            return mangle_glob(g->pkg, g->name);
        }
        char *base = gen_ident_name(cg, left, line);
        const char *bt = infer_ident_name(cg, left, line);
        return xasprintf("(%s)%s%s", base, struct_access(cg, bt),
                         sanitize_ident(right));
    }
    GlobSym *g = glob_find(cg, cg->cur_pkg, name);
    if (g)
        return mangle_glob(g->pkg, g->name);
    {
        /* A bare function name used as a value -- emitted as the plain
         * C symbol, which IS the function pointer. Same precedence as
         * infer_ident_name: variables and globals first. */
        FuncSig *fs = sig_find_in(cg, cg->cur_pkg, name);
        if (fs && !fs->method_of)
            return fs->is_extern ? xasprintf("sl_x_%s", fs->name)
                                 : mangle_func(fs->pkg, fs->name);
    }
    return sanitize_ident(name);
}

/* The shortest text C reads back as exactly `v`. This was "%g" -- six
 * significant digits -- so `let pi = 3.141592653589793;` compiled to
 * 3.14159 and 123456789.125 to 123457000: every float literal with more
 * than six digits was silently a different number. */
char *gen_float_literal(double v) {
    char buf[64];
    for (int prec = 1; prec <= 17; prec++) {
        snprintf(buf, sizeof(buf), "%.*g", prec, v);
        if (strtod(buf, NULL) == v)
            break;
    }
    if (!strpbrk(buf, ".eE"))
        strcat(buf, ".0");
    return xstrdup(buf);
}

char *panic_at(CG *cg, int line) {
    if (cg->cur_func && cg->cur_pkg)
        return xasprintf("\"%s.%s:%d\"", cg->cur_pkg, cg->cur_func, line);
    if (cg->cur_func)
        return xasprintf("\"%s:%d\"", cg->cur_func, line);
    return xasprintf("\"main:%d\"", line);
}

/* Whether conv_to_str below has a conversion for `t`: what to_str's type
 * check asks, so an unconvertible argument is a located error naming the
 * fix rather than conv_to_str's internal one. Keep the two in step. */
int str_convertible(CG *cg, const char *t) {
    return is_str(t) || is_int(t) || is_flt(t) || !strcmp(t, "bool") ||
           is_bytes(t) || is_wire(t) || is_fault(t) || is_peer(t) ||
           (is_enum(cg, t) && !is_tagged_enum(cg, t));
}

/* Convert any scalar/bytes value to a slang str (C string). */
char *conv_to_str(CG *cg, const char *t, char *expr) {
    if (is_str(t))
        return expr;
    if (is_int(t) && is_signed_int(t))
        return xasprintf("sl_str_from_int((long long)(%s))", expr);
    if (is_int(t))
        return xasprintf("sl_str_from_uint((unsigned long long)(%s))", expr);
    if (!strcmp(t, "f32"))
        return xasprintf("sl_str_from_f32((float)(%s))", expr);
    if (is_flt(t))
        return xasprintf("sl_str_from_float((double)(%s))", expr);
    if (!strcmp(t, "bool"))
        return xasprintf("sl_str_from_bool(%s)", expr);
    if (is_bytes(t))
        return xasprintf("sl_str_from_bytes(%s)", expr);
    if (is_wire(t))
        return xasprintf("sl_str_from_wire(%s)", expr);
    if (is_fault(t))
        return xasprintf("sl_str_from_fault(%s)", expr);
    if (is_peer(t))
        return xasprintf("sl_str_from_peer(%s)", expr);
    if (is_enum(cg, t)) {
        char *m = mangle_enum(t);
        EnumDef *ed = enum_find_canon(cg, t);
        return xasprintf("sl_enum_name((int32_t)(%s), %s_names, %s_values, %d)",
                         expr, m, m, ed->nvariants);
    }
    cg_error(0, "internal: no str conversion for %s", t);
    return NULL; /* unreachable */
}

char *gen_string_concat(CG *cg, Expr *e, const char *lt,
                               const char *rt) {
    /* lhs/rhs would otherwise be embedded directly as sl_str_concat's
     * two arguments, whose relative evaluation order C leaves
     * unspecified -- sequence them into named temps (Tier 10's
     * liveness pass assumes left-to-right; this is what makes that
     * true of the generated C). Generated and sequenced one at a
     * time, not both-then-sequence: if rhs is itself a nested call
     * needing lhs's value protected across its own execution (Tier
     * 10's pending-value tracking), lhs's temp has to already exist
     * by the time rhs is generated (see gen_call's own comment on
     * this exact ordering requirement). */
    const char *sc = ctype_of(cg, "str");
    StrBuf prelude;
    sb_init(&prelude);
    int seq_id = cg->tmp_id++;
    int ambient_mark = cg->ambient_count;
    char *a = conv_to_str(cg, lt, gen_expr(cg, e->as.binary.lhs));
    a = sequence_one(cg, seq_id, 0, sc, "str", a, e->as.binary.lhs, &prelude);
    char *b = conv_to_str(cg, rt, gen_expr(cg, e->as.binary.rhs));
    b = sequence_one(cg, seq_id, 1, sc, "str", b, e->as.binary.rhs, &prelude);
    cg->ambient_count = ambient_mark;
    if (codegen_get_mem_mode() == SL_MEM_MODE_TRITIER) {
        /* A string literal is a C literal in .rodata, never an RC block:
           releasing it is a runtime no-op, but under -O2 GCC inlines the
           header write and warns (-Wstringop-overflow) about rc at -8. */
        Expr *le = e->as.binary.lhs, *re = e->as.binary.rhs;
        int rel_a = strcmp(lt, "str") != 0 ||
                    (expr_is_rc_fresh(le) && le->kind != EX_STRING);
        int rel_b = strcmp(rt, "str") != 0 ||
                    (expr_is_rc_fresh(re) && re->kind != EX_STRING);
        return xasprintf("({ %sconst char *_sl_sc = sl_str_concat(%s, %s); %s%s_sl_sc; })",
                         prelude.data, a, b,
                         rel_a ? xasprintf("sl_release_str((void *)%s); ", a) : "",
                         rel_b ? xasprintf("sl_release_str((void *)%s); ", b) : "");
    }
    return xasprintf("({ %ssl_str_concat(%s, %s); })", prelude.data, a, b);
}

static int expr_is_flat(CG *cg, Expr *e) {
    switch (e->kind) {
    case EX_INT:
    case EX_FLOAT:
    case EX_BOOL:
    case EX_STRING:
    case EX_BYTES:
        return 1;
    case EX_IDENT:
        return strcmp(e->as.ident.name, "none") != 0;
    case EX_CAST:
        return expr_is_flat(cg, e->as.cast.operand);
    case EX_UNARY:
        return expr_is_flat(cg, e->as.unary.operand);
    case EX_FIELD:
        return expr_is_flat(cg, e->as.field.base);
    case EX_BINARY: {
        const char *op = e->as.binary.op;
        if (!strcmp(op, "??"))
            return 0;
        if (!strcmp(op, "+")) {
            const char *lt = infer_type(cg, e->as.binary.lhs);
            const char *rt = infer_type(cg, e->as.binary.rhs);
            if (is_str(lt) || is_str(rt) || is_fault(lt) || is_fault(rt) ||
                is_enum(cg, lt) || is_enum(cg, rt) ||
                (is_bytes(lt) && is_bytes(rt)) ||
                (is_arr(lt) && is_arr(rt)))
                return 0;
        }
        return expr_is_flat(cg, e->as.binary.lhs) &&
               expr_is_flat(cg, e->as.binary.rhs);
    }
    default:
        return 0;
    }
}

static int expr_nonzero_int_lit(Expr *e) {
    if (e->kind == EX_CAST)
        return expr_nonzero_int_lit(e->as.cast.operand);
    if (e->kind == EX_UNARY && !strcmp(e->as.unary.op, "-") &&
        e->as.unary.operand->kind == EX_INT)
        return e->as.unary.operand->as.int_lit.value != 0;
    return e->kind == EX_INT && e->as.int_lit.value != 0;
}

/* A literal -1 (possibly cast): dividing by it needs no zero check but is
 * still the one divisor that overflows (see the division below). */
static int expr_minus_one_lit(Expr *e) {
    if (e->kind == EX_CAST)
        return expr_minus_one_lit(e->as.cast.operand);
    if (e->kind == EX_UNARY && !strcmp(e->as.unary.op, "-") &&
        e->as.unary.operand->kind == EX_INT)
        return e->as.unary.operand->as.int_lit.value == 1;
    return e->kind == EX_INT && e->as.int_lit.value == -1;
}

/* Bit width of an integer type, for the shift-count range check. */
static int int_bit_width(const char *t) {
    if (!strcmp(t, "i8") || !strcmp(t, "u8")) return 8;
    if (!strcmp(t, "i16") || !strcmp(t, "u16")) return 16;
    if (!strcmp(t, "i32") || !strcmp(t, "u32")) return 32;
    return 64; /* int, i64, u64, duration */
}

/* A shift by a constant that is already in range needs no check at all --
 * which is the overwhelmingly common case in protocol code (`b[0] << 16`),
 * so the safety below costs nothing on the hot path. */
static int shift_count_in_range_lit(Expr *rhs, int width) {
    if (rhs->kind != EX_INT) return 0;
    long long v = rhs->as.int_lit.value;
    return v >= 0 && v < (long long)width;
}

/* An integer literal operand, possibly negated. */
static int expr_is_int_lit(Expr *e) {
    if (e->kind == EX_UNARY && !strcmp(e->as.unary.op, "-"))
        e = e->as.unary.operand;
    return e->kind == EX_INT;
}

/* C gives a literal that fits in 32 bits the type `int`, so
 * `60 * 1000000000` -- two slang ints -- was multiplied in 32 bits and
 * wrapped before the outer cast to long long could help. Casting a
 * literal operand to the result's C type makes the arithmetic happen at
 * the width slang says it has. */
static char *lit_at_width(CG *cg, Expr *operand, const char *t, char *code) {
    (void)cg;
    if (!expr_is_int_lit(operand) || !is_int(t))
        return code;
    return xasprintf("((%s)%s)", map_type(t), code);
}

char *gen_numeric_binary(CG *cg, Expr *e, const char *result_t) {
    const char *op = e->as.binary.op;
    const char *lt = infer_type(cg, e->as.binary.lhs);
    const char *rt = infer_type(cg, e->as.binary.rhs);
    int flat = expr_is_flat(cg, e->as.binary.lhs) &&
               expr_is_flat(cg, e->as.binary.rhs);
    /* A shift count is a count, not an operand: it keeps its own width
     * rather than being cast to the result type, so `x << n` cannot
     * silently wrap n when x is narrow. */
    int is_shift = !strcmp(op, "<<") || !strcmp(op, ">>");
    const char *bcast_t = is_shift ? "int" : result_t;
    char *a;
    char *b;
    StrBuf prelude;
    sb_init(&prelude);
    int ambient_mark = cg->ambient_count;
    if (flat) {
        a = maybe_cast(cg, result_t, lt, gen_expr(cg, e->as.binary.lhs));
        a = lit_at_width(cg, e->as.binary.lhs, result_t, a);
        b = maybe_cast(cg, bcast_t, rt, gen_expr(cg, e->as.binary.rhs));
        b = lit_at_width(cg, e->as.binary.rhs, bcast_t, b);
    } else {
        const char *rc = ctype_of(cg, result_t);
        int seq_id = cg->tmp_id++;
        a = maybe_cast(cg, result_t, lt, gen_expr(cg, e->as.binary.lhs));
        a = lit_at_width(cg, e->as.binary.lhs, result_t, a);
        a = sequence_one(cg, seq_id, 0, rc, result_t, a, e->as.binary.lhs,
                         &prelude);
        b = maybe_cast(cg, bcast_t, rt, gen_expr(cg, e->as.binary.rhs));
        b = lit_at_width(cg, e->as.binary.rhs, bcast_t, b);
        b = sequence_one(cg, seq_id, 1, ctype_of(cg, bcast_t), bcast_t, b,
                         e->as.binary.rhs, &prelude);
    }
    cg->ambient_count = ambient_mark;

    /* Out-of-range shift counts are undefined behaviour in C. slang
     * already refuses to leave that kind of hole open (bounds-checked
     * indexing, div-by-zero) and this one matters more than most: in a
     * server the count can come from the wire. Same panic machinery as
     * division by zero, carrying pkg.func:line, and elided entirely when
     * the count is a constant already in range. */
    if (is_shift && !shift_count_in_range_lit(e->as.binary.rhs,
                                              int_bit_width(result_t))) {
        const char *ty = map_type(result_t);
        char *at = panic_at(cg, e->line);
        int width = int_bit_width(result_t);
        if (flat)
            return xasprintf(
                "((%s) < 0 || (%s) >= %d ? "
                "(sl_rt_error_at(\"shift count out of range\", "
                "(long long)(%s), %d, %s), (%s)0) "
                ": ((%s)((%s) %s (%s))))",
                b, b, width, b, width, at, ty, ty, a, op, b);
        return xasprintf(
            "({ %s((%s) < 0 || (%s) >= %d ? "
            "(sl_rt_error_at(\"shift count out of range\", "
            "(long long)(%s), %d, %s), (%s)0) "
            ": ((%s)((%s) %s (%s)))); })",
            prelude.data, b, b, width, b, width, at, ty, ty, a, op, b);
    }
    /* A signed MIN / -1 overflows: undefined in C, and x86-64's idiv
     * raises SIGFPE for it (quotient and remainder alike), killing the
     * process. slang's integers wrap, so the answer is defined: a / -1 is
     * the two's-complement negation (MIN stays MIN) and a % -1 is 0, as in
     * Go. Computed in unsigned arithmetic, never by idiv. */
    if ((!strcmp(op, "/") || !strcmp(op, "%")) && is_int(result_t)) {
        const char *ty = map_type(result_t);
        int sgn = is_signed_int(result_t);
        char *wrapped = !strcmp(op, "/")
                            ? xasprintf("((%s)(0ULL - (unsigned long long)(%s)))", ty, a)
                            : xasprintf("((%s)0)", ty);
        if (sgn && expr_minus_one_lit(e->as.binary.rhs)) {
            if (flat)
                return wrapped;
            return xasprintf("({ %s%s; })", prelude.data, wrapped);
        }
        if (!expr_nonzero_int_lit(e->as.binary.rhs)) {
            char *at = panic_at(cg, e->line);
            char *minus_one = sgn ? xasprintf("(%s) == -1 ? %s : ", b, wrapped)
                                  : xstrdup("");
            if (flat)
                return xasprintf(
                    "((%s) == 0 ? (sl_rt_error_at(\"division by zero\", 0, 0, %s), "
                    "(%s)0) : %s((%s)((%s) %s (%s))))",
                    b, at, ty, minus_one, ty, a, op, b);
            return xasprintf(
                "({ %s((%s) == 0 ? (sl_rt_error_at(\"division by zero\", 0, 0, %s), "
                "(%s)0) : %s((%s)((%s) %s (%s)))); })",
                prelude.data, b, at, ty, minus_one, ty, a, op, b);
        }
    }
    if (flat)
        return xasprintf("((%s)((%s) %s (%s)))", map_type(result_t), a, op,
                         b);
    return xasprintf("({ %s((%s)((%s) %s (%s))); })", prelude.data,
                     map_type(result_t), a, op, b);
}

char *gen_comparison(CG *cg, Expr *e, const char *lt, const char *rt) {
    const char *op = e->as.binary.op;
    int widen = !(is_str(lt) && is_str(rt)) && !(is_bytes(lt) && is_bytes(rt)) &&
                !(is_fault(lt) && is_fault(rt)) &&
                !(is_peer(lt) && is_peer(rt)) &&
                !(is_until(lt) && is_until(rt)) &&
                !(is_enum(cg, lt) && is_enum(cg, rt)) &&
                !(!strcmp(lt, "bool") && !strcmp(rt, "bool"));
    const char *pt = widen ? promote(lt, rt) : NULL;
    const char *seq_t = !strcmp(lt, "bool") && !strcmp(rt, "bool") ? "bool"
                        : is_str(lt) && is_str(rt)     ? "str"
                        : is_bytes(lt) && is_bytes(rt) ? "bytes"
                        : is_fault(lt) && is_fault(rt) ? "fault"
                        : is_peer(lt) && is_peer(rt)   ? "peer"
                        : is_until(lt) && is_until(rt) ? "until"
                        : is_enum(cg, lt) && is_enum(cg, rt) ? lt
                                                       : pt;
    const char *ct = ctype_of(cg, seq_t);
    /* An operand that is a temporary is released after the comparison,
       by the name it was sequenced into: never flat. */
    int tmp_l = rc_is_tmp(cg, e->as.binary.lhs, lt);
    int tmp_r = rc_is_tmp(cg, e->as.binary.rhs, rt);
    int flat = expr_is_flat(cg, e->as.binary.lhs) &&
               expr_is_flat(cg, e->as.binary.rhs) && !tmp_l && !tmp_r;
    StrBuf prelude;
    sb_init(&prelude);
    int ambient_mark = cg->ambient_count;
    char *a = gen_expr(cg, e->as.binary.lhs);
    if (widen)
        a = maybe_cast(cg, pt, lt, a);
    char *b;
    if (flat) {
        b = gen_expr(cg, e->as.binary.rhs);
        if (widen)
            b = maybe_cast(cg, pt, rt, b);
    } else {
        int seq_id = cg->tmp_id++;
        a = sequence_one(cg, seq_id, 0, ct, seq_t, a, e->as.binary.lhs,
                         &prelude);
        b = gen_expr(cg, e->as.binary.rhs);
        if (widen)
            b = maybe_cast(cg, pt, rt, b);
        b = sequence_one(cg, seq_id, 1, ct, seq_t, b, e->as.binary.rhs,
                         &prelude);
    }
    cg->ambient_count = ambient_mark;
    char *cmp;
    if (is_str(lt) && is_str(rt))
        cmp = xasprintf("(strcmp(%s, %s) %s 0)", a, b, op);
    else if (is_bytes(lt) && is_bytes(rt))
        cmp = xasprintf("%ssl_bytes_eq(%s, %s)", strcmp(op, "==") ? "!" : "",
                        a, b);
    else if (is_fault(lt) && is_fault(rt))
        cmp = xasprintf("%ssl_fault_eq(%s, %s)", strcmp(op, "==") ? "!" : "",
                        a, b);
    else if (is_peer(lt) && is_peer(rt))
        cmp = xasprintf("%ssl_peer_eq(%s, %s)", strcmp(op, "==") ? "!" : "",
                        a, b);
    else
        cmp = xasprintf("(%s %s %s)", a, op, b);
    if (flat)
        return cmp;
    if (tmp_l || tmp_r) {
        int id = cg->tmp_id++;
        return xasprintf("({ %sbool _sl_cmp%d = %s; %s%s_sl_cmp%d; })",
                         prelude.data, id, cmp,
                         rc_tmp_release(cg, e->as.binary.lhs, lt, a),
                         rc_tmp_release(cg, e->as.binary.rhs, rt, b), id);
    }
    return xasprintf("({ %s%s; })", prelude.data, cmp);
}

/* Tier 10: every builtin allocates (or could -- e.g. push growing the
 * backing array) except a handful of pure reads (len, bytes_ptr,
 * chan_close's own memcpy-free implementation, ...); rather than
 * auditing each runtime helper's own allocation behavior, every
 * branch below uniformly wraps its result with wrap_safepoint (its
 * own NULL-result_ctype path already produces a valid void statement-
 * expression, so the void-returning builtins -- chan_send, chan_close,
 * exit, del -- need no special-casing beyond computing NULL for
 * result_ctype). push/chan_send/has/del are the only 2-argument
 * builtins (the other ~10 take exactly one, so have no sibling to
 * protect against) and get the same incremental sequence_one
 * treatment gen_call's own arguments do -- generate, cast, sequence,
 * one at a time -- which also closes a Risk 1 gap these 4 sites never
 * went through the original sequencing fix for (their 2 arguments
 * were embedded directly as sibling call arguments to the runtime
 * helper, unspecified evaluation order). */
char *gen_builtin_call(CG *cg, Expr *e, int *handled) {
    const char *name = e->as.call.name;
    *handled = 1;
    move_consume(cg, e);

    if (!strcmp(name, "__pg_rows_as")) return pg_rows_gen(cg, e);

    if (!strcmp(name, "len")) {
        const char *t = infer_type(cg, e->as.call.args[0]);
        char *a = gen_expr(cg, e->as.call.args[0]);
        char *inner;
        if (is_str(t))
            inner = xasprintf("((long long)strlen(%s))", a);
        else if (is_map(t))
            inner = xasprintf("((%s)->count)", a);
        else if (is_wire(t))
            inner = xasprintf("((%s).len)", a);
        else
            inner = xasprintf("((%s)->len)", a);
        return wrap_safepoint(cg, e, ctype_of(cg, "int"), NULL, inner);
    }
    if (!strcmp(name, "push")) {
        const char *at = infer_type(cg, e->as.call.args[0]);
        char *elem = arr_elem(at);
        const char *vsaved = expect_push(cg, elem);
        const char *vt = infer_type(cg, e->as.call.args[1]);
        cg->expect = vsaved;
        StrBuf prelude;
        sb_init(&prelude);
        int seq_id = cg->tmp_id++;
        int ambient_mark = cg->ambient_count;
        char *xs = gen_expr(cg, e->as.call.args[0]);
        xs = sequence_one(cg, seq_id, 0, ctype_of(cg, at), at, xs,
                          e->as.call.args[0], &prelude);
        char *v = maybe_cast(cg, elem, vt, gen_expr(cg, e->as.call.args[1]));
        v = sequence_one(cg, seq_id, 1, ctype_of(cg, elem), elem, v,
                         e->as.call.args[1], &prelude);
        const char *ec = ctype_of(cg, elem);
        /* An element with no GC reference in it ([int], [float], a
         * pointer-free struct) needs no write barrier, and while the list
         * has room nothing can allocate: the store is the whole push, with
         * no safepoint and no call. Only growing takes the bracketed path.
         * Every push used to take it -- a bracket, a call, a preemption
         * bracket and a barrier: 30-200 ns, where Go's append is ~2 ns. */
        {
            char *ret = rc_store_retain(cg, elem, "_sl_rcp",
                                        expr_is_rc_fresh(e->as.call.args[1]));
            if (ret[0])
                v = xasprintf("({ %s _sl_rcp = %s; %s_sl_rcp; })", ec, v, ret);
        }
        if (elem_trace_flag(cg, elem) == 2) {
            char *slow = wrap_safepoint(
                cg, e, NULL, NULL,
                xasprintf("sl_arr_push(_sl_a, &_sl_v, sizeof(%s))", ec));
            char *fast = xasprintf(
                "({ %s _sl_v = %s; sl_arr *_sl_a = %s; "
                "if (__builtin_expect(_sl_a->len < _sl_a->cap, 1)) "
                "((%s *)(void *)_sl_a->data)[_sl_a->len++] = _sl_v; "
                "else %s; _sl_a; })",
                ec, v, xs, ec, slow);
            cg->ambient_count = ambient_mark;
            if (prelude.data && prelude.data[0])
                return xasprintf("({ %s%s; })", prelude.data, fast);
            return fast;
        }
        const char *share_push = rc_store_share(cg, elem, "_sl_a", "_sl_v");
        char *inner = xasprintf(
            "({ %s _sl_v = %s; sl_arr *_sl_a = %s; %ssl_arr_push(_sl_a, "
            "&_sl_v, sizeof(%s)); _sl_a; })",
            ec, v, xs, share_push, ec);
        /* Tier 10: wrap_safepoint must see xs/v's ambient registrations
         * -- unlike gen_call's own arguments, sl_arr_push is a native C
         * helper with no safepoint bracket of its own to protect them
         * once "passed"; THIS call's own bracket (built by
         * wrap_safepoint below) is the only thing that can. Popping
         * ambient before this call (the pattern gen_call's tail uses,
         * safe there only because a real slang callee protects its own
         * params once entered) left the freshly-built value being
         * pushed completely unrooted at this bracket's own entry
         * checkin -- caught by a stress test forcing a real collection
         * exactly there. */
        char *result = wrap_safepoint(cg, e, ctype_of(cg, at), prelude.data, inner);
        cg->ambient_count = ambient_mark;
        return result;
    }
    if (!strcmp(name, "pop")) {
        const char *at = infer_type(cg, e->as.call.args[0]);
        char *elem = arr_elem(at);
        char *xs = gen_expr(cg, e->as.call.args[0]);
        const char *ec = ctype_of(cg, elem);
        char *inner = xasprintf(
            "({ sl_arr *_sl_a = %s; *(%s *)(void *)sl_arr_pop(_sl_a, "
            "sizeof(%s)); })",
            xs, ec, ec);
        return wrap_safepoint(cg, e, ec, NULL, inner);
    }
    if (!strcmp(name, "to_str")) {
        const char *t = infer_type(cg, e->as.call.args[0]);
        char *a = gen_expr(cg, e->as.call.args[0]);
        char *inner = conv_to_str(cg, t, a);
        /* A call's result carries its own reference (expr_is_rc_fresh);
           to_str of a str is that str, so it takes one. `let b = to_str(a)`
           otherwise released a twice. */
        if (is_str(t) && !expr_is_rc_fresh(e->as.call.args[0]) &&
            codegen_get_mem_mode() == SL_MEM_MODE_TRITIER)
            inner = xasprintf("({ const char *_sl_ts = %s; "
                              "sl_retain_str((void *)_sl_ts); _sl_ts; })",
                              inner);
        return wrap_safepoint(cg, e, ctype_of(cg, "str"), NULL, inner);
    }
    if (!strcmp(name, "inspect")) {
        const char *t = infer_type(cg, e->as.call.args[0]);
        char *a = gen_expr(cg, e->as.call.args[0]);
        /* The builder lives in a C local inside a GNU statement
         * expression; sl_inspect_sb_finish hands its buffer back as
         * the str result with no copy. Depth starts at 0: the top
         * level is never capped, only nesting past
         * SL_INSPECT_MAX_DEPTH is. */
        int id = cg->tmp_id++;
        char *stmt =
            inspect_append_stmt(cg, t, a, xasprintf("&_sl_sb%d", id), "0");
        char *inner =
            xasprintf("({ sl_inspect_sb _sl_sb%d; sl_inspect_sb_init(&_sl_sb%d);"
                      " %s sl_inspect_sb_finish(&_sl_sb%d); })",
                      id, id, stmt, id);
        free(stmt);
        return wrap_safepoint(cg, e, ctype_of(cg, "str"), NULL, inner);
    }
    if (!strcmp(name, "to_bytes")) {
        char *a = gen_expr(cg, e->as.call.args[0]);
        /* A wire (arena memory, not GC-owned) is copied into bytes in one
           allocation. Without this, stdlib/http copied its receive buffer
           a byte at a time -- `out = out + one_byte` -- on EVERY recv, so
           reading a request was quadratic in its size: a 50KB body took a
           second, a 200KB one about fifteen. */
        if (is_wire(infer_type(cg, e->as.call.args[0]))) {
            int id = cg->tmp_id++;
            char *inner = xasprintf("({ sl_wire _sl_tw%d = %s; "
                                    "sl_bytes_new(_sl_tw%d.ptr, _sl_tw%d.len); })",
                                    id, a, id, id);
            return wrap_safepoint(cg, e, ctype_of(cg, "bytes"), NULL, inner);
        }
        char *inner = xasprintf("sl_bytes_from_str(%s)", a);
        return wrap_safepoint(cg, e, ctype_of(cg, "bytes"), NULL, inner);
    }
    if (!strcmp(name, "bytes_ptr")) {
        char *a = gen_expr(cg, e->as.call.args[0]);
        char *inner = xasprintf("((void *)(%s)->ptr)", a);
        return wrap_safepoint(cg, e, ctype_of(cg, "rawptr"), NULL, inner);
    }
    if (!strcmp(name, "wire_put") || !strcmp(name, "wire_put_bytes")) {
        char *w = gen_expr(cg, e->as.call.args[0]);
        char *off = gen_expr(cg, e->as.call.args[1]);
        char *src = gen_expr(cg, e->as.call.args[2]);
        const char *fn = !strcmp(name, "wire_put_bytes")
                             ? "sl_wire_put_bytes"
                             : "sl_wire_put";
        char *inner = xasprintf("%s(%s, %s, %s)", fn, w, off, src);
        return wrap_safepoint(cg, e, "long long", NULL, inner);
    }
    if (!strcmp(name, "make_chan")) {
        /* cg->expect must still hold the annotated chan[T] target,
         * exactly as ctor_infer relies on for some/none/ok/err.
         * Same elem flag fix as gen_list: type_has_gc_roots. */
        const char *ct = infer_type(cg, e);
        char *elem = chan_elem(ct);
        char *a = gen_expr(cg, e->as.call.args[0]);
        char *inner = xasprintf("sl_chan_new(sizeof(%s), (int)(%s), %d)",
                                ctype_of(cg, elem), a, elem_trace_flag(cg, elem));
        return wrap_safepoint(cg, e, ctype_of(cg, ct), NULL, inner);
    }
    if (!strcmp(name, "chan_send")) {
        const char *ct = infer_type(cg, e->as.call.args[0]);
        char *elem = chan_elem(ct);
        StrBuf prelude;
        sb_init(&prelude);
        int seq_id = cg->tmp_id++;
        int ambient_mark = cg->ambient_count;
        char *ch = gen_expr(cg, e->as.call.args[0]);
        ch = sequence_one(cg, seq_id, 0, ctype_of(cg, ct), ct, ch,
                          e->as.call.args[0], &prelude);
        const char *saved = expect_push(cg, elem);
        const char *vt = infer_type(cg, e->as.call.args[1]);
        char *v = gen_expr(cg, e->as.call.args[1]);
        cg->expect = saved;
        v = maybe_cast(cg, elem, vt, v);
        v = sequence_one(cg, seq_id, 1, ctype_of(cg, elem), elem, v,
                         e->as.call.args[1], &prelude);
        int id = cg->tmp_id++;
        char *cv = xasprintf("_sl_cv%d", id);
        const char *rc_send = xasprintf(
            "%s%s", rc_publish(cg, elem, cv),
            rc_store_retain(cg, elem, cv, expr_is_rc_fresh(e->as.call.args[1])));
        char *inner = xasprintf(
            "({ %s _sl_cv%d = %s; %ssl_chan_send(%s, &_sl_cv%d); })",
            ctype_of(cg, elem), id, v, rc_send, ch, id);
        /* Tier 10: see push's own comment (above) -- sl_chan_send is a
         * native C helper with no bracket of its own; ch/v must still
         * be ambiently registered when wrap_safepoint builds this
         * call's bracket below. */
        char *result = wrap_safepoint(cg, e, NULL, prelude.data, inner);
        cg->ambient_count = ambient_mark;
        return result;
    }
    if (!strcmp(name, "chan_recv")) {
        const char *ct = infer_type(cg, e->as.call.args[0]);
        char *elem = chan_elem(ct);
        char *ch = gen_expr(cg, e->as.call.args[0]);
        int id = cg->tmp_id++;
        const char *ec = ctype_of(cg, elem);
        const char *oc = opt_cname(cg, elem);
        const char *otrace = type_has_gc_roots(cg, elem)
                                  ? xasprintf("sl_gc_trace_%s", oc)
                                  : "NULL";
        /* Tier 10: _sl_co%d is allocated, then sl_chan_recv (which can
         * BLOCK, possibly for a long time, waiting on the channel) is
         * called before _sl_co%d is stored anywhere reachable. A
         * blocked thread is deliberately exempt from other threads'
         * collection waits (it can't be mutating the heap while
         * blocked) -- but that exemption means a collection CAN run
         * concurrently while this thread sits inside sl_chan_recv, and
         * _sl_co%d, sitting only in a C local with no bracket of its
         * own protecting it, would be swept out from under this
         * statement. This can't be fixed by the OUTER bracket's static
         * roots array (built before _sl_co%d even exists) the way an
         * ordinary sequenced argument is -- it needs its OWN nested
         * bracket, entered right after allocation and held open across
         * the blocking call specifically. Found via a stress test
         * forcing a real, concurrent collection through spawn+chan
         * (tests/spawn_isolation at a lowered threshold) -- the same
         * root cause as sl_net_recv/sl_net_tls_recv (runtime_net.c/
         * runtime_tls.c), fixed the same way there.
         *
         * The wait is also long enough for minors to PROMOTE _sl_co%d:
         * it survives every one it sits through. The received value is
         * young, so storing it into the now-old box is an old->young
         * edge that needs the write barrier, or the next minor frees the
         * value while the box still holds it (found by the minor
         * verifier on tests/chan_recv_promoted). */
        /* The opt is a value built after the receive: no box to keep
         * rooted across the wait, none to be promoted during it, no
         * barrier. The received value sits in the channel (traced) until
         * sl_chan_recv copies it out, and the bracket below spans that. */
        (void)otrace;
        int rid = cg->tmp_id++;
        char *inner = xasprintf(
            "({ %s _sl_cv%d; "
            "sl_safepoint _sl_rcv%d; sl_rt_safepoint_enter_s(SL_SELF(), &_sl_rcv%d, NULL, 0); "
            "int _sl_rcvok%d = sl_chan_recv(%s, &_sl_cv%d); "
            "sl_rt_safepoint_exit_s(SL_SELF()); "
            "_sl_rcvok%d ? (%s){ .has = true, .v = _sl_cv%d } : (%s){ .has = false }; })",
            ec, id,
            rid, rid,
            rid, ch, id,
            rid, oc, id, oc);
        return wrap_safepoint(cg, e, oc, NULL, inner);
    }
    if (!strcmp(name, "join_wait")) {
        if (e->as.call.nargs == 1 && e->as.call.args[0]->kind == EX_SPAWN)
            e->as.call.args[0]->as.spawn.joined = 1;
        const char *jt = infer_type(cg, e->as.call.args[0]);
        char *elem = join_elem(jt);
        char *h = gen_expr(cg, e->as.call.args[0]);
        const char *ec = ctype_of(cg, elem);
        const char *rt = xasprintf("result[%s,str]", elem);
        const char *rc = res_cname(cg, elem, "str");
        const char *rct = ctype_of(cg, rt);
        (void)rc;
        int id = cg->tmp_id++;
        /* The handle is evaluated ONCE, into _sl_jh. It used to be spliced
         * into both sl_join_wait(...) and sl_join_err(...), so for
         * `join_wait(spawn f())` a failure SPAWNED f A SECOND TIME to ask
         * the fresh, unfinished copy for its error: the real message was
         * lost ("task panicked"), and any side effect of f ran twice.
         *
         * The handle is also a GC root for the whole wait. Written inline,
         * the join object is referenced only by this expression, and a
         * collection while this task is parked could otherwise free it.
         * Its slot starts NULL and is filled once the spawn has run; the
         * collector reads roots when it scans, not when the bracket opens,
         * and sl_gc_mark ignores NULL. The error is read inside the bracket
         * because sl_join_err can allocate.
         *
         * The result is a value built after the wait, so there is no box
         * to be promoted while this task waits, and no barrier to need. */
        char *inner = xasprintf(
            "({ %s _sl_jv%d; "
            "void *_sl_jwr%d_roots[] = { NULL }; "
            "sl_safepoint _sl_jwr%d; sl_rt_safepoint_enter_s(SL_SELF(), &_sl_jwr%d, _sl_jwr%d_roots, 1); "
            "sl_join *_sl_jh%d = %s; "
            "_sl_jwr%d_roots[0] = (void *)_sl_jh%d; "
            "int _sl_jok%d = sl_join_wait(_sl_jh%d, &_sl_jv%d); "
            "%s _sl_jr%d = _sl_jok%d ? (%s){ .ok = true, .v = _sl_jv%d } "
            ": (%s){ .ok = false, .e = sl_join_err(_sl_jh%d) }; "
            "sl_rt_safepoint_exit_s(SL_SELF()); "
            "_sl_jr%d; })",
            ec, id,
            id,
            id, id, id,
            id, h,
            id, id,
            id, id, id,
            rct, id, id, rct, id, rct, id,
            id);
        return wrap_safepoint(cg, e, rct, NULL, inner);
    }
    if (!strcmp(name, "chan_close")) {
        char *ch = gen_expr(cg, e->as.call.args[0]);
        char *inner = xasprintf("sl_chan_close(%s)", ch);
        return wrap_safepoint(cg, e, NULL, NULL, inner);
    }
    if (!strcmp(name, "to_int") || !strcmp(name, "to_float")) {
        int isint = !strcmp(name, "to_int");
        const char *vt = isint ? "int" : "float";
        const char *rt = isint ? "result[int,str]" : "result[float,str]";
        const char *rc = res_cname(cg, vt, "str");
        const char *rct = ctype_of(cg, rt);
        char *a = gen_expr(cg, e->as.call.args[0]);
        int id = cg->tmp_id++;
        /* No allocation: the result is a value, and the error strings
         * sl_str_parse_* hand back are string LITERALS, assigned straight
         * into .e (sl_gc_mark ignores addresses it never allocated).
         *
         * The message does not echo the offending input. The caller has
         * it, and building that string here would put an allocation
         * back. */
        (void)rc;
        char *inner = xasprintf(
            "({ %s _sl_pv%d = 0; const char *_sl_pe%d = \"\"; "
            "int _sl_pok%d = sl_str_parse_%s(%s, &_sl_pv%d, &_sl_pe%d); "
            "_sl_pok%d ? (%s){ .ok = true, .v = _sl_pv%d } "
            ": (%s){ .ok = false, .e = _sl_pe%d }; })",
            isint ? "long long" : "double", id, id,
            id, isint ? "int" : "f64", a, id, id,
            id, rct, id, rct, id);
        return wrap_safepoint(cg, e, rct, NULL, inner);
    }
    if (!strcmp(name, "__enum_from_int") || !strcmp(name, "__enum_from_str")) {
        /* Same shape as to_int/to_float just above: one allocation, the
         * result struct built directly by a flag + out-index scan
         * (sl_enum_from_int/sl_enum_from_str, runtime/sl_containers.c),
         * with the error text a compile-time string literal (naming the
         * enum, not the bad input -- same reasoning as to_int's comment
         * above: the caller already has the input, and building a
         * message here would be a second allocation). */
        int isint = !strcmp(name, "__enum_from_int");
        const char *et = e->as.call.enum_ty;
        const char *rt = xasprintf("result[%s,str]", et);
        const char *rc = res_cname(cg, et, "str");
        const char *rct = ctype_of(cg, rt);
        char *a = gen_expr(cg, e->as.call.args[0]);
        char *m = mangle_enum(et);
        EnumDef *ed = enum_find_canon(cg, et);
        int id = cg->tmp_id++;
        (void)rc;
        char *inner = xasprintf(
            "({ int32_t _sl_eidx%d = -1; "
            "int _sl_eok%d = sl_enum_from_%s(%s, %s_%s, %d, &_sl_eidx%d); "
            "_sl_eok%d ? (%s){ .ok = true, .v = (int32_t)%s_values[_sl_eidx%d] } "
            ": (%s){ .ok = false, .e = \"not a valid %s variant\" }; })",
            id,
            id, isint ? "int" : "str", a, m, isint ? "values" : "names",
            ed->nvariants, id,
            id, rct, m, id,
            rct, ed->name);
        return wrap_safepoint(cg, e, rct, NULL, inner);
    }
    if (!strcmp(name, "make_mutex")) {
        char *inner = xstrdup("sl_mutex_new()");
        return wrap_safepoint(cg, e, ctype_of(cg, "mutex"), NULL, inner);
    }
    if (!strcmp(name, "mutex_lock") || !strcmp(name, "mutex_unlock")) {
        /* Like chan_send/chan_recv, these park: the handle must stay
         * ambiently registered across the call, which wrap_safepoint's
         * bracket does. */
        char *m = gen_expr(cg, e->as.call.args[0]);
        char *inner = xasprintf("sl_%s(%s)", name, m);
        return wrap_safepoint(cg, e, NULL, NULL, inner);
    }
    if (!strcmp(name, "mutex_trylock")) {
        char *m = gen_expr(cg, e->as.call.args[0]);
        char *inner = xasprintf("(sl_mutex_trylock(%s) != 0)", m);
        return wrap_safepoint(cg, e, ctype_of(cg, "bool"), NULL, inner);
    }
    if (!strcmp(name, "to_le") || !strcmp(name, "to_be")) {
        const char *t = infer_type(cg, e->as.call.args[0]);
        char *a = gen_expr(cg, e->as.call.args[0]);
        if (is_signed_int(t))
            a = xasprintf("(unsigned long long)(long long)(%s)", a);
        else
            a = xasprintf("(unsigned long long)(%s)", a);
        char *inner = xasprintf("sl_%s(%s)", name, a);
        return wrap_safepoint(cg, e, ctype_of(cg, "bytes"), NULL, inner);
    }
    if (!strcmp(name, "from_le") || !strcmp(name, "from_be")) {
        char *a = gen_expr(cg, e->as.call.args[0]);
        char *inner = xasprintf("((long long)sl_%s(%s))", name, a);
        return wrap_safepoint(cg, e, ctype_of(cg, "int"), NULL, inner);
    }
    if (!strcmp(name, "arena_new")) {
        char *a = gen_expr(cg, e->as.call.args[0]);
        char *inner = xasprintf("sl_arena_new(%s)", a);
        return wrap_safepoint(cg, e, ctype_of(cg, "arena"), NULL, inner);
    }
    if (!strcmp(name, "until_of")) {
        char *a = gen_expr(cg, e->as.call.args[0]);
        char *inner = xasprintf("sl_until_of(%s)", a);
        return wrap_safepoint(cg, e, ctype_of(cg, "until"), NULL, inner);
    }
    if (!strcmp(name, "until_never")) {
        char *inner = xstrdup("sl_until_never()");
        return wrap_safepoint(cg, e, ctype_of(cg, "until"), NULL, inner);
    }
    if (!strcmp(name, "until_min")) {
        char *a = gen_expr(cg, e->as.call.args[0]);
        char *b = gen_expr(cg, e->as.call.args[1]);
        char *inner = xasprintf("(sl_until_min(%s, %s))", a, b);
        return wrap_safepoint(cg, e, ctype_of(cg, "until"), NULL, inner);
    }
    if (!strcmp(name, "until_hit")) {
        char *a = gen_expr(cg, e->as.call.args[0]);
        char *inner = xasprintf("(sl_until_hit(%s))", a);
        return wrap_safepoint(cg, e, ctype_of(cg, "bool"), NULL, inner);
    }
    if (!strcmp(name, "fault_timeout") || !strcmp(name, "fault_reset") ||
        !strcmp(name, "fault_closed") || !strcmp(name, "fault_io") ||
        !strcmp(name, "fault_refused")) {
        char *inner = xasprintf("sl_%s()", name);
        return wrap_safepoint(cg, e, ctype_of(cg, "fault"), NULL, inner);
    }
    if (!strcmp(name, "fault_kind")) {
        char *a = gen_expr(cg, e->as.call.args[0]);
        char *inner = xasprintf("((long long)sl_fault_kind(%s))", a);
        return wrap_safepoint(cg, e, ctype_of(cg, "int"), NULL, inner);
    }
    if (!strcmp(name, "fault_code")) {
        char *a = gen_expr(cg, e->as.call.args[0]);
        char *inner = xasprintf("((long long)sl_fault_code(%s))", a);
        return wrap_safepoint(cg, e, ctype_of(cg, "int"), NULL, inner);
    }
    if (!strcmp(name, "fault_op")) {
        char *a = gen_expr(cg, e->as.call.args[0]);
        char *inner = xasprintf("(sl_fault_opof(%s))", a);
        return wrap_safepoint(cg, e, ctype_of(cg, "str"), NULL, inner);
    }
    if (!strcmp(name, "err_of")) {
        const char *rt = infer_type(cg, e->as.call.args[0]);
        char *tv, *tev;
        result_te(rt, &tv, &tev);
        const char *rc = res_cname(cg, tv, tev);
        char *a = gen_expr(cg, e->as.call.args[0]);
        char *at = panic_at(cg, e->line);
        char *inner;
        if (type_is_gc_ptr(cg, rt))
            inner = xasprintf(
                "({ %s *_sl_r = %s; if (_sl_r->ok) sl_rt_error_at(\"err_of on ok "
                "result\", 0, 0, %s); _sl_r->e; })",
                rc, a, at);
        else
            inner = xasprintf(
                "({ %s _sl_r = %s; if (_sl_r.ok) sl_rt_error_at(\"err_of on ok "
                "result\", 0, 0, %s); _sl_r.e; })",
                rc, a, at);
        /* The error is a piece of the result: it takes its own reference,
           as a call's result must (expr_is_rc_fresh). A temporary result
           is released after (builtin_borrows_arg). */
        {
            char *ret = rc_store_retain(cg, tev, "_sl_eo", 0);
            if (ret[0])
                inner = xasprintf("({ %s _sl_eo = %s; %s_sl_eo; })",
                                  ctype_of(cg, tev), inner, ret);
        }
        return wrap_safepoint(cg, e, ctype_of(cg, tev), NULL, inner);
    }
    if (!strcmp(name, "peer_v4")) {
        char *a = gen_expr(cg, e->as.call.args[0]);
        char *b = gen_expr(cg, e->as.call.args[1]);
        char *c = gen_expr(cg, e->as.call.args[2]);
        char *d = gen_expr(cg, e->as.call.args[3]);
        char *port = gen_expr(cg, e->as.call.args[4]);
        char *inner = xasprintf("sl_peer_v4(%s, %s, %s, %s, %s)", a, b, c,
                                d, port);
        return wrap_safepoint(cg, e, ctype_of(cg, "peer"), NULL, inner);
    }
    if (!strcmp(name, "peer_port")) {
        char *a = gen_expr(cg, e->as.call.args[0]);
        char *inner = xasprintf("((long long)sl_peer_port(%s))", a);
        return wrap_safepoint(cg, e, ctype_of(cg, "int"), NULL, inner);
    }
    if (!strcmp(name, "trip_new")) {
        char *inner = xstrdup("sl_trip_new()");
        return wrap_safepoint(cg, e, ctype_of(cg, "trip"), NULL, inner);
    }
    if (!strcmp(name, "link_listen")) {
        if (e->as.call.nargs == 2) {
            StrBuf prelude;
            sb_init(&prelude);
            int seq_id = cg->tmp_id++;
            int ambient_mark = cg->ambient_count;
            char *p = gen_expr(cg, e->as.call.args[0]);
            p = sequence_one(cg, seq_id, 0, ctype_of(cg, "int"), "int", p,
                             e->as.call.args[0], &prelude);
            char *r = gen_expr(cg, e->as.call.args[1]);
            r = sequence_one(cg, seq_id, 1, ctype_of(cg, "int"), "int", r,
                             e->as.call.args[1], &prelude);
            char *inner = xasprintf("sl_link_listen_reuse(%s, %s)", p, r);
            char *result = wrap_safepoint(
                cg, e, ctype_of(cg, "result[link,fault]"), prelude.data,
                inner);
            cg->ambient_count = ambient_mark;
            return result;
        }
        char *a = gen_expr(cg, e->as.call.args[0]);
        char *inner = xasprintf("sl_link_listen(%s)", a);
        return wrap_safepoint(cg, e, ctype_of(cg, "result[link,fault]"),
                              NULL, inner);
    }
    if (!strcmp(name, "link_dial")) {
        StrBuf prelude;
        sb_init(&prelude);
        int seq_id = cg->tmp_id++;
        int ambient_mark = cg->ambient_count;
        char *h = gen_expr(cg, e->as.call.args[0]);
        h = sequence_one(cg, seq_id, 0, ctype_of(cg, "str"), "str", h,
                         e->as.call.args[0], &prelude);
        char *p = gen_expr(cg, e->as.call.args[1]);
        p = sequence_one(cg, seq_id, 1, ctype_of(cg, "int"), "int", p,
                         e->as.call.args[1], &prelude);
        char *u = gen_expr(cg, e->as.call.args[2]);
        u = sequence_one(cg, seq_id, 2, ctype_of(cg, "until"), "until", u,
                         e->as.call.args[2], &prelude);
        char *inner = xasprintf("sl_link_dial(%s, %s, %s)", h, p, u);
        char *result = wrap_safepoint(cg, e,
                                      ctype_of(cg, "result[link,fault]"),
                                      prelude.data, inner);
        cg->ambient_count = ambient_mark;
        return result;
    }
    if (!strcmp(name, "panic")) {
        char *m = gen_expr(cg, e->as.call.args[0]);
        char *inner = xasprintf("sl_rt_panic(%s, %s)", m, panic_at(cg, e->line));
        return wrap_safepoint(cg, e, NULL, NULL, inner);
    }
    if (!strcmp(name, "assert")) {
        /* The message is built only when the assertion FAILS: a ternary,
           not a call with both arguments evaluated up front, so
           assert(ok, "got " + to_str(x)) costs a string concatenation per
           failure rather than per check. */
        char *c = gen_expr(cg, e->as.call.args[0]);
        char *m = e->as.call.nargs == 2 ? gen_expr(cg, e->as.call.args[1])
                                        : xstrdup("\"assertion failed\"");
        char *inner = xasprintf("((%s) ? (void)0 : sl_rt_panic(%s, %s))", c, m,
                                panic_at(cg, e->line));
        return wrap_safepoint(cg, e, NULL, NULL, inner);
    }
    if (!strcmp(name, "exit")) {
        char *a = gen_expr(cg, e->as.call.args[0]);
        char *inner = xasprintf("exit((int)(%s))", a);
        return wrap_safepoint(cg, e, NULL, NULL, inner);
    }
    if (!strcmp(name, "has") || !strcmp(name, "del")) {
        const char *t = infer_type(cg, e->as.call.args[0]);
        char *k, *v;
        map_kv(t, &k, &v);
        const char *kc = ctype_of(cg, k);
        StrBuf prelude;
        sb_init(&prelude);
        int seq_id = cg->tmp_id++;
        int ambient_mark = cg->ambient_count;
        char *m = gen_expr(cg, e->as.call.args[0]);
        m = sequence_one(cg, seq_id, 0, ctype_of(cg, t), t, m,
                         e->as.call.args[0], &prelude);
        const char *ikt = infer_type(cg, e->as.call.args[1]);
        char *ix = maybe_cast(cg, k, ikt, gen_expr(cg, e->as.call.args[1]));
        ix = sequence_one(cg, seq_id, 1, kc, k, ix, e->as.call.args[1],
                          &prelude);
        char *inner;
        const char *rc;
        if (!strcmp(name, "has")) {
            inner = xasprintf("({ %s _sl_k = %s; sl_map_has(%s, &_sl_k); })",
                              kc, ix, m);
            rc = ctype_of(cg, "bool");
        } else {
            inner = xasprintf("({ %s _sl_k = %s; sl_map_del(%s, &_sl_k); })",
                              kc, ix, m);
            rc = NULL;
        }
        /* Tier 10: see push's own comment (above) -- m/ix must still be
         * ambiently registered when wrap_safepoint builds this call's
         * bracket below. */
        char *result = wrap_safepoint(cg, e, rc, prelude.data, inner);
        cg->ambient_count = ambient_mark;
        return result;
    }
    *handled = 0;
    return NULL;
}

/* Generate an option/result constructor expression (some/ok/err).
 * 'none' is an identifier and is handled directly in gen_expr. */
char *gen_ctor(CG *cg, Expr *e) {
    const char *name = e->as.call.name;
    Expr *arg = e->as.call.args[0];
    /* ctor_infer validates and returns opt[T] / result[T,E]; cg->expect
     * must still be active while generating the argument so nested
     * none/ok/err resolve correctly */
    const char *ty = ctor_infer(cg, e);
    char *target;
    if (!strcmp(name, "some")) {
        target = opt_inner(ty);
    } else {
        char *tv, *tev;
        result_te(ty, &tv, &tev);
        target = !strcmp(name, "ok") ? tv : tev;
    }
    const char *saved = expect_push(cg, target);
    const char *at = infer_type(cg, arg);
    char *v = gen_expr(cg, arg);
    cg->expect = saved;
    v = maybe_cast(cg, target, at, v);
    if (codegen_get_mem_mode() == SL_MEM_MODE_TRITIER &&
        type_is_rc_managed(cg, target) && !expr_is_rc_fresh(arg)) {
        v = xasprintf("({ %s _sl_rcw = %s; %s((void *)_sl_rcw); _sl_rcw; })",
                      ctype_of(cg, target), v, rc_retain_fn(target));
    } else if (codegen_get_mem_mode() == SL_MEM_MODE_TRITIER &&
               type_is_rc_value(cg, target) && !expr_is_rc_fresh(arg)) {
        v = xasprintf("({ %s _sl_rcw = %s; %s_sl_rcw; })",
                      ctype_of(cg, target), v, rc_val_op_str(cg, "_sl_rcw", target, 3));
    }
    move_consume(cg, arg);
    const char *cn = ctype_of(cg, ty);
    /* The payload is evaluated BEFORE the wrapper is allocated, into
     * _sl_cv. The other order held the fresh wrapper in a C local that
     * no safepoint knew about while the payload ran -- and a payload
     * containing a call (ok(Msg { body: msg_body(c) })) enters a
     * safepoint, which can collect, which swept the wrapper; the
     * `_sl_c->v = ...` store then wrote into freed memory another
     * object had been given. Hidden for as long as the collector
     * treated each task's recent allocations as roots. Holding the
     * payload unregistered across sl_gc_alloc instead is safe: an
     * allocation never collects (see sl_gc_alloc_fin). */
    const char *vc = ctype_of(cg, target);
    char *inner;
    /* Generational barrier for the wrapper stores below (_sl_c->v /
     * _sl_c->e / _sl_c->has's sibling): the wrapper is YOUNG (just
     * allocated), so no barrier is needed for THESE stores -- but the
     * same reasoning does NOT extend to res/opt unwrapping or field
     * projection elsewhere; those go through the struct-field barrier
     * in stmt.c. Newborn-into-newborn stores never create old->young
     * edges by construction. */
    if (!strcmp(name, "some")) {
        /* An opt is a value: some() allocates nothing and is no
         * safepoint, like ok()/err() below. */
        (void)vc;
        return xasprintf("((%s){ .has = true, .v = %s })", cn, v);
    } else {
        /* A result is a value (see type_is_gc_ptr): building one
         * allocates nothing. Designated initializers zero the side not
         * set, which rooting and tracing rely on. */
        /* Nor can it park, so it is no safepoint either: the bracket
         * every ok()/err() used to take is gone with the allocation. */
        if (!strcmp(name, "ok"))
            return xasprintf("((%s){ .ok = true, .v = %s })", cn, v);
        return xasprintf("((%s){ .ok = false, .e = %s })", cn, v);
    }
    /* Tier 10: some()/ok()/err() allocate directly (GC_malloc), so
     * this is a real safepoint too -- liveness.c doesn't special-case
     * ctor names, e->live_set is populated for this EX_CALL node
     * exactly like any other (see wrap_safepoint). arg has already
     * been generated above; a single argument has no sibling to
     * protect against, so no sequence_one/ambient handling is needed
     * here beyond what wrap_safepoint itself does. */
    return wrap_safepoint(cg, e, cn, NULL, inner);
}

/* Generate a call into a native package (time/net). Numeric arguments
 * are widened to the C parameter types of the runtime helpers. */

/* Builtins that only read argument `i` (of type `at`): their result never
 * is, or points into, that argument. to_str returns a str argument itself,
 * and err_of a piece of its argument, so neither is listed for those. */
static int builtin_borrows_arg(const char *name, int i, const char *at) {
    (void)i;
    static const char *const all[] = {
        "len", "to_int", "to_float", "to_bytes", "has", "del", "inspect",
        "to_le", "to_be", "from_le", "from_be", "err_of", "join_wait",
        "chan_recv", "chan_close", "mutex_lock", "mutex_unlock",
        "wire_put", "wire_put_bytes", NULL,
    };
    for (int k = 0; all[k]; k++)
        if (!strcmp(name, all[k]))
            return 1;
    if (!strcmp(name, "to_str"))
        return !at || !is_str(at); /* NULL: asked by name only */
    /* assert's message is built only when the assert fails: hoisting it
       would build it every time (and err_of(r) in one panics on ok). */
    return 0;
}

char *gen_call(CG *cg, Expr *e) {
    const char *name = e->as.call.name;
    if (!strcmp(name, "print") || !strcmp(name, "println"))
        cg_error(e->line,
                 "%s() is a statement and cannot be used inside an "
                 "expression",
                 name);

    if (!strcmp(name, "some") || !strcmp(name, "ok") ||
        !strcmp(name, "err"))
        return gen_ctor(cg, e);

    if (!strcmp(name, "__enum_ctor")) {
        EnumDef *ed = enum_find_canon(cg, e->as.call.enum_ty);
        int v = e->as.call.enum_variant;
        char *m = mangle_enum(ed->canonical);
        int nargs = e->as.call.nargs;
        char **names = (char **)xmalloc(sizeof(char *) * (size_t)(nargs ? nargs : 1));
        StrBuf prelude;
        sb_init(&prelude);
        int seq_id = nargs > 1 ? cg->tmp_id++ : -1;
        int ambient_mark = cg->ambient_count;
        for (int i = 0; i < nargs; i++) {
            const char *pt = ed->v_types[v][i];
            const char *saved = expect_push(cg, pt);
            const char *at = infer_type(cg, e->as.call.args[i]);
            char *a = gen_expr(cg, e->as.call.args[i]);
            cg->expect = saved;
            char *casted = maybe_cast(cg, pt, at, a);
            if (codegen_get_mem_mode() == SL_MEM_MODE_TRITIER &&
                type_is_rc_managed(cg, pt) && !expr_is_rc_fresh(e->as.call.args[i])) {
                casted = xasprintf("({ %s _sl_rcw = %s; %s((void *)_sl_rcw); _sl_rcw; })",
                                   ctype_of(cg, pt), casted, rc_retain_fn(pt));
            } else if (codegen_get_mem_mode() == SL_MEM_MODE_TRITIER &&
                       type_is_rc_value(cg, pt) && !expr_is_rc_fresh(e->as.call.args[i])) {
                casted = xasprintf("({ %s _sl_rcw = %s; %s_sl_rcw; })",
                                   ctype_of(cg, pt), casted, rc_val_op_str(cg, "_sl_rcw", pt, 3));
            }
            names[i] = sequence_one(cg, seq_id, i, ctype_of(cg, pt), pt,
                                    casted, e->as.call.args[i], &prelude);
            move_consume(cg, e->as.call.args[i]);
        }
        cg->ambient_count = ambient_mark;
        StrBuf call;
        sb_init(&call);
        sb_append(&call, xasprintf("%s_mk_v%d(", m, v));
        for (int i = 0; i < nargs; i++) {
            if (i) sb_append(&call, ", ");
            sb_append(&call, names[i]);
        }
        sb_putc(&call, ')');
        if (prelude.len > 0)
            return xasprintf("({ %s%s; })", prelude.data, call.data);
        return call.data;
    }

    int handled = 0;
    if (is_builtin_name(name)) {
        /* A builtin that only reads an argument leaves a temporary one
           (len(f()), to_int(a + b)) to be released after it: bound to a
           C temp first, which the builtin's own code then names. */
        StrBuf pre, post;
        sb_init(&pre);
        sb_init(&post);
        int ntmp = 0;
        for (int i = 0; i < e->as.call.nargs; i++) {
            Expr *a = e->as.call.args[i];
            /* Asked by name first: inferring an argument before its
               builtin sets the expected type fails for err(...) and
               friends (chan_send(ch, err(msg))). */
            if (!builtin_borrows_arg(name, i, NULL))
                continue;
            const char *at = infer_type(cg, a);
            if (!builtin_borrows_arg(name, i, at) || !rc_is_tmp(cg, a, at))
                continue;
            char *tn = xasprintf("_sl_bt%d", cg->tmp_id++);
            sb_append(&pre, xasprintf("%s %s = %s; ", ctype_of(cg, at), tn,
                                      gen_expr(cg, a)));
            sb_append(&post, rc_tmp_release(cg, a, at, tn));
            a->c_tmp = tn;
            ntmp++;
        }
        char *r = gen_builtin_call(cg, e, &handled);
        for (int i = 0; i < e->as.call.nargs; i++)
            e->as.call.args[i]->c_tmp = NULL;
        if (handled && ntmp) {
            const char *rt = infer_type(cg, e);
            if (!rt || !rt[0] || !strcmp(rt, "void"))
                return xasprintf("({ %s(void)(%s); %s})", pre.data, r,
                                 post.data);
            int id = cg->tmp_id++;
            return xasprintf("({ %s%s _sl_br%d = %s; %s_sl_br%d; })",
                             pre.data, ctype_of(cg, rt), id, r, post.data, id);
        }
        if (handled)
            return r;
    }

    FuncSig *sig = NULL;
    char *selfexpr = NULL;
    char *callee = NULL; /* set only for a call through a fn value */
    /* A callee that is an EXPRESSION (not a name) is generated first and
     * hoisted into a temp ahead of the arguments below: C leaves the order
     * of a function designator and its arguments unspecified, and `pick()(f())`
     * must run pick() before f(). */
    const char *callee_expr_t = NULL;
    const char *recv_t = NULL;
    char *left, *right;
    if (split_dotted(name, &left, &right)) {
        const char *pkg = import_try(cg, left);
        if (pkg) {
            if (!strcmp(pkg, "json") && is_native_pkg(cg, pkg))
                return json_call_gen(cg, right, e);
            sig = sig_find_in(cg, pkg, right);
            if (!sig && is_native_pkg(cg, pkg))
                return native_gen(cg, pkg, right, e);
            if (!sig)
                sig = generic_call_sig(cg, pkg, right, e);
            if (!sig)
                cg_error(e->line, "package '%s' has no function '%s'%s", pkg,
                         right, suggest_function(cg, pkg, right));
            if (!sig->is_pub)
                cg_error(e->line,
                         "function '%s' is not exported from package '%s'",
                         right, pkg);
        } else {
            recv_t = infer_ident_name(cg, left, e->line);
            if (type_is_arena(recv_t)) {
                char *self = gen_ident_name(cg, left, e->line);
                char *innerw;
                if (type_wrap(recv_t, &innerw) == TW_NONE)
                    self = xasprintf("(&(%s))", self);
                if (!strcmp(right, "alloc")) {
                    const char *vt = infer_type(cg, e->as.call.args[0]);
                    const char *ct = ctype_of(cg, vt);
                    char *v = maybe_cast(cg, vt, vt,
                                         gen_expr(cg, e->as.call.args[0]));
                    move_consume(cg, e->as.call.args[0]);
                    char *inner = xasprintf(
                        "({ %s *_sl_ap = (%s *)sl_arena_alloc(%s, sizeof(%s), "
                        "_Alignof(%s)); *_sl_ap = (%s); _sl_ap; })",
                        ct, ct, self, ct, ct, v);
                    return wrap_safepoint(cg, e, xasprintf("%s *", ct), NULL,
                                          inner);
                }
                if (!strcmp(right, "alloc_bytes")) {
                    char *n = gen_expr(cg, e->as.call.args[0]);
                    char *inner = xasprintf(
                        "((uint8_t *)sl_arena_alloc(%s, (size_t)(%s), 1))",
                        self, n);
                    return wrap_safepoint(cg, e, "uint8_t *", NULL, inner);
                }
                if (!strcmp(right, "reset")) {
                    char *inner = xasprintf("sl_arena_reset(%s)", self);
                    return wrap_safepoint(cg, e, NULL, NULL, inner);
                }
                if (!strcmp(right, "left")) {
                    char *inner = xasprintf("sl_arena_left(%s)", self);
                    return wrap_safepoint(cg, e, "long long", NULL, inner);
                }
                if (!strcmp(right, "wire")) {
                    char *n = gen_expr(cg, e->as.call.args[0]);
                    char *inner = xasprintf(
                        "({ long long _sl_n = %s; sl_wire_make((unsigned "
                        "char *)sl_arena_alloc(%s, (size_t)_sl_n, 1), "
                        "_sl_n); })",
                        n, self);
                    return wrap_safepoint(cg, e, ctype_of(cg, "wire"), NULL,
                                          inner);
                }
                cg_error(e->line, "type 'arena' has no method '%s'", right);
            }
            if (type_is_trip(recv_t)) {
                char *self = gen_ident_name(cg, left, e->line);
                char *innerw;
                if (type_wrap(recv_t, &innerw) != TW_NONE)
                    self = xasprintf("(*(%s))", self);
                if (!strcmp(right, "pull")) {
                    char *inner = xasprintf("sl_trip_pull(%s)", self);
                    return wrap_safepoint(cg, e, NULL, NULL, inner);
                }
                if (!strcmp(right, "down")) {
                    char *inner = xasprintf("(sl_trip_down(%s))", self);
                    return wrap_safepoint(cg, e, ctype_of(cg, "bool"), NULL,
                                          inner);
                }
                cg_error(e->line, "type 'trip' has no method '%s'", right);
            }
            if (type_is_link(recv_t)) {
                char *self = gen_ident_name(cg, left, e->line);
                char *innerw;
                if (type_wrap(recv_t, &innerw) == TW_NONE)
                    self = xasprintf("(&(%s))", self);
                if (!strcmp(right, "accept")) {
                    char *u = gen_expr(cg, e->as.call.args[0]);
                    char *inner = xasprintf("sl_link_accept(%s, %s)", self,
                                            u);
                    return wrap_safepoint(cg, e,
                                          ctype_of(cg, "result[link,fault]"),
                                          NULL, inner);
                }
                if (!strcmp(right, "send") || !strcmp(right, "recv") ||
                    !strcmp(right, "send_bytes") ||
                    !strcmp(right, "send_static")) {
                    StrBuf prelude;
                    sb_init(&prelude);
                    int seq_id = cg->tmp_id++;
                    int ambient_mark = cg->ambient_count;
                    const char *wt =
                        infer_type(cg, e->as.call.args[0]);
                    char *w = gen_expr(cg, e->as.call.args[0]);
                    char *u = NULL;
                    const char *op = right;
                    if (!strcmp(right, "send_bytes")) {
                        char *b = w;
                        b = sequence_one(cg, seq_id, 0,
                                         ctype_of(cg, "bytes"), "bytes", b,
                                         e->as.call.args[0], &prelude);
                        u = gen_expr(cg, e->as.call.args[1]);
                        u = sequence_one(cg, seq_id, 1,
                                         ctype_of(cg, "until"), "until", u,
                                         e->as.call.args[1], &prelude);
                        /* a temporary (send_bytes(serialize(r), ..)) is
                           released once sent; b is bound already, being
                           read twice */
                        char *rel = rc_tmp_release(cg, e->as.call.args[0],
                                                   "bytes", b);
                        char *inner =
                            rel[0]
                                ? xasprintf("({ %s _sl_sbr = sl_link_send_bytes(%s, %s->ptr, %s->len, %s); %s_sl_sbr; })",
                                            ctype_of(cg, "result[int,fault]"),
                                            self, b, b, u, rel)
                                : xasprintf("sl_link_send_bytes(%s, %s->ptr, %s->len, %s)",
                                            self, b, b, u);
                        char *result = wrap_safepoint(
                            cg, e, ctype_of(cg, "result[int,fault]"),
                            prelude.data, inner);
                        cg->ambient_count = ambient_mark;
                        (void)wt;
                        return result;
                    }
                    if (!strcmp(right, "send_static")) {
                        Expr *lit = e->as.call.args[0];
                        if (lit->kind != EX_BYTES)
                            cg_error(e->line,
                                     "link.send_static() expects a bytes literal (got %s)",
                                     wt);
                        char *u2 = gen_expr(cg, e->as.call.args[1]);
                        u2 = sequence_one(cg, seq_id, 0,
                                          ctype_of(cg, "until"), "until", u2,
                                          e->as.call.args[1], &prelude);
                        char *inner = xasprintf(
                            "sl_link_send_static(%s, sl_bytes_static((const unsigned char *)%s, %lld), %s)",
                            self,
                            c_bytes_literal(lit->as.bytes_lit.data,
                                            lit->as.bytes_lit.len),
                            lit->as.bytes_lit.len, u2);
                        char *result = wrap_safepoint(
                            cg, e, ctype_of(cg, "result[int,fault]"),
                            prelude.data, inner);
                        cg->ambient_count = ambient_mark;
                        (void)wt;
                        (void)w;
                        return result;
                    }
                    w = sequence_one(cg, seq_id, 0, ctype_of(cg, "wire"),
                                     "wire", w, e->as.call.args[0],
                                     &prelude);
                    u = gen_expr(cg, e->as.call.args[1]);
                    u = sequence_one(cg, seq_id, 1, ctype_of(cg, "until"),
                                     "until", u, e->as.call.args[1],
                                     &prelude);
                    (void)wt;
                    (void)op;
                    char *inner = xasprintf("sl_link_%s(%s, %s, %s)", right,
                                            self, w, u);
                    char *result = wrap_safepoint(
                        cg, e, ctype_of(cg, "result[int,fault]"),
                        prelude.data, inner);
                    cg->ambient_count = ambient_mark;
                    return result;
                }
                if (!strcmp(right, "split")) {
                    char *inner = xasprintf("sl_link_split(%s)", self);
                    return wrap_safepoint(cg, e,
                                          ctype_of(cg, "result[link,fault]"),
                                          NULL, inner);
                }
                if (!strcmp(right, "tls_accept")) {
                    StrBuf prelude;
                    sb_init(&prelude);
                    int seq_id = cg->tmp_id++;
                    int ambient_mark = cg->ambient_count;
                    char *ctx = gen_expr(cg, e->as.call.args[0]);
                    ctx = sequence_one(cg, seq_id, 0, ctype_of(cg, "rawptr"),
                                       "rawptr", ctx, e->as.call.args[0],
                                       &prelude);
                    char *u = gen_expr(cg, e->as.call.args[1]);
                    u = sequence_one(cg, seq_id, 1, ctype_of(cg, "until"),
                                     "until", u, e->as.call.args[1],
                                     &prelude);
                    char *inner = xasprintf("sl_link_tls_accept(%s, %s, %s)",
                                            self, ctx, u);
                    char *result = wrap_safepoint(
                        cg, e, ctype_of(cg, "result[int,fault]"),
                        prelude.data, inner);
                    cg->ambient_count = ambient_mark;
                    return result;
                }
                if (!strcmp(right, "peer")) {
                    char *inner = xasprintf("sl_link_peer(%s)", self);
                    return wrap_safepoint(cg, e, ctype_of(cg, "peer"), NULL,
                                          inner);
                }
                if (!strcmp(right, "port")) {
                    char *inner = xasprintf("sl_link_port(%s)", self);
                    return wrap_safepoint(cg, e, ctype_of(cg, "int"), NULL,
                                          inner);
                }
                if (!strcmp(right, "peer_certs")) {
                    char *inner = xasprintf("sl_link_peer_certs(%s)", self);
                    return wrap_safepoint(cg, e, ctype_of(cg, "bytes"), NULL,
                                          inner);
                }
                cg_error(e->line, "type 'link' has no method '%s'", right);
            }
            StructDef *sd = struct_of_type(cg, recv_t);
            int fld = -1;
            if (!sd)
                cg_error(e->line, "call to undefined function '%s'", name);
            /* A fn-typed FIELD wins over a method of the same name --
             * see infer_call's copy of this for the reasoning. The
             * callee is the field access itself. */
            for (int i = 0; i < sd->nfields; i++) {
                if (!strcmp(sd->fields[i], right) && is_fn(sd->ftypes[i])) {
                    fld = i;
                    break;
                }
            }
            if (fld >= 0) {
                char *base = gen_ident_name(cg, left, e->line);
                sig = fn_sig_of_type(cg, sd->ftypes[fld], name, e->line);
                callee = xasprintf("((%s)%s%s)", base,
                                   struct_access(cg, recv_t),
                                   sanitize_ident(right));
                recv_t = NULL;
                goto have_sig;
            }
            sig = method_find(cg, sd, right, e->line);
            if (!sig)
                cg_error(e->line, "type '%s' has no method '%s'%s",
                         sd->canonical, right, suggest_method(cg, sd, right));
            if (!sig->is_pub && strcmp(sd->pkg, cg->cur_pkg))
                cg_error(e->line,
                         "method '%s' is not exported from package '%s'",
                         right, sd->pkg);
            selfexpr = gen_ident_name(cg, left, e->line);
        }
    } else if (e->as.call.callee) {
        /* Calling through an arbitrary expression holding a function
         * value. A C function pointer is callable directly, so the
         * generated callee is just that expression, parenthesised. */
        const char *ct = infer_type(cg, e->as.call.callee);
        if (!is_fn(ct))
            cg_error(e->line,
                     "this expression is not callable (type %s)", ct);
        sig = fn_sig_of_type(cg, ct, "<function value>", e->line);
        callee = gen_expr(cg, e->as.call.callee);
        callee_expr_t = ct;
    } else {
        const char *fvt = fn_var_type(cg, name);
        if (fvt) {
            /* Calling through a variable. The callee is the variable
             * itself -- a C function pointer is callable directly. */
            sig = fn_sig_of_type(cg, fvt, name, e->line);
            callee = gen_ident_name(cg, name, e->line);
        } else {
            sig = sig_find_in(cg, cg->cur_pkg, name);
            if (!sig)
                sig = generic_call_sig(cg, cg->cur_pkg, name, e);
            if (!sig)
                cg_error(e->line, "call to undefined function '%s'%s", name,
                         suggest_function(cg, NULL, name));
        }
    }
have_sig:;

    int argi = 0;
    if (selfexpr) {
        char *si = NULL, *ri = NULL;
        TypeWrap sw = type_wrap(sig->param_slang[0], &si);
        TypeWrap rw = type_wrap(recv_t, &ri);
        if (sw == TW_REF || sw == TW_REFMUT) {
            if (rw == TW_REF && sw == TW_REFMUT)
                cg_error(e->line,
                         "cannot call '&mut %s' method '%s' on a shared "
                         "reference of type %s",
                         si, sig->name, recv_t);
            if (rw == TW_NONE)
                selfexpr = xasprintf("(&(%s))", selfexpr);
            else
                selfexpr = maybe_cast(cg, sig->param_slang[0], recv_t, selfexpr);
        } else {
            selfexpr = maybe_cast(cg, sig->param_slang[0], recv_t, selfexpr);
        }
        free(si);
        free(ri);
        argi = 1;
    }
    /* Explicit arguments would otherwise be embedded directly as
     * sibling call arguments, whose relative evaluation order C
     * leaves unspecified -- sequence them via sequence_one (the
     * primary Risk 1 case: foo(bar(), baz()); see its own comment for
     * why each argument is generated-and-sequenced one at a time,
     * rather than all-generated-then-sequenced -- required for
     * bar()'s temp to already be registered by the time baz() is
     * generated). selfexpr is never sequenced alongside them: a
     * method receiver is always a plain identifier in this language
     * (never a call/allocation of its own), so it has no ordering
     * hazard to guard against, and nothing to register either. */
    int nargs = e->as.call.nargs;
    char **names = (char **)xmalloc(sizeof(char *) * (size_t)(nargs > 0 ? nargs : 1));
    StrBuf prelude;
    sb_init(&prelude);
    StrBuf rc_epilogue;
    sb_init(&rc_epilogue);
    if (callee_expr_t) {
        /* a fn value is a plain C function pointer: no GC roots, so this
         * only fixes the order, and registers nothing */
        callee = sequence_one(cg, cg->tmp_id++, 0,
                              ctype_of(cg, callee_expr_t), callee_expr_t,
                              callee, e->as.call.callee, &prelude);
    }
    int has_rc_tmp = 0;
    if (codegen_get_mem_mode() == SL_MEM_MODE_TRITIER && !sig->is_extern) {
        for (int i = 0; i < nargs; i++) {
            Expr *arg = e->as.call.args[i];
            const char *pt = sig->param_slang[argi + i];
            char *tw_in = NULL;
            TypeWrap tw = type_wrap(pt, &tw_in);
            free(tw_in);
            if (arg->kind != EX_STRING && expr_is_rc_fresh(arg) &&
                tw != TW_OWN &&
                (type_is_rc_managed(cg, pt) || type_is_rc_value(cg, pt))) {
                has_rc_tmp = 1;
                break;
            }
        }
    }
    int seq_id = (nargs > 1 || has_rc_tmp) ? cg->tmp_id++ : -1;
    int ambient_mark = cg->ambient_count;
    for (int i = 0; i < nargs; i++) {
        const char *pt = sig->param_slang[argi + i];
        const char *saved = expect_push(cg, pt);
        const char *at = infer_type(cg, e->as.call.args[i]);
        char *a = gen_expr(cg, e->as.call.args[i]);
        cg->expect = saved;
        char *casted = maybe_cast(cg, pt, at, a);
        const char *ctype = ctype_of(cg, pt);
        names[i] = sequence_one(cg, seq_id, i, ctype, pt,
                                casted, e->as.call.args[i], &prelude);
        if (codegen_get_mem_mode() == SL_MEM_MODE_TRITIER && !sig->is_extern &&
            e->as.call.args[i]->kind != EX_STRING &&
            expr_is_rc_fresh(e->as.call.args[i])) {
            char *tw_in = NULL;
            TypeWrap tw = type_wrap(pt, &tw_in);
            free(tw_in);
            if (tw != TW_OWN) {
                if (type_is_rc_managed(cg, pt))
                    sb_append(&rc_epilogue, xasprintf("%s((void *)%s); ",
                                                      rc_release_fn(pt), names[i]));
                else if (type_is_rc_value(cg, pt))
                    sb_append(&rc_epilogue, rc_val_op_str(cg, names[i], pt, 0));
            }
        }
    }
    StrBuf sb;
    sb_init(&sb);
    char *mangled = callee ? callee
                           : sig->is_extern ? xasprintf("sl_x_%s", sig->name)
                                            : mangle_sig(sig);
    sb_append(&sb, mangled);
    sb_putc(&sb, '(');
    if (selfexpr) {
        sb_append(&sb, selfexpr);
    }
    for (int i = 0; i < nargs; i++) {
        if (i || argi)
            sb_append(&sb, ", ");
        sb_append(&sb, names[i]);
    }
    sb_putc(&sb, ')');
    move_consume(cg, e);
    if (rc_epilogue.len > 0) {
        int rid = cg->tmp_id++;
        char *wrapped;
        if (sig->ret_slang)
            wrapped = xasprintf("({ %s _sl_cr%d = %s; %s_sl_cr%d; })",
                                ctype_of(cg, sig->ret_slang), rid, sb.data,
                                rc_epilogue.data, rid);
        else
            wrapped = xasprintf("({ %s; %s})", sb.data, rc_epilogue.data);
        sb_init(&sb);
        sb_append(&sb, wrapped);
    }

    /* Tier 10: bracket this call with a root list built from the
     * liveness pass's own live_set for this node (see wrap_safepoint)
     * PLUS whatever's still on cg->ambient_roots -- which, critically,
     * still includes THIS call's own just-sequenced argument temps
     * (ambient_mark is not restored until after wrap_safepoint runs,
     * below). e->live_set deliberately excludes a call's own arguments
     * (live_expr's EX_CALL case, liveness.c: they're "the callee's
     * concern from the moment they're passed"), but that's only true
     * once CONTROL has actually entered the callee -- this bracket's
     * own entry checkin fires BEFORE the call itself executes, while
     * the arguments are still just local temps in the caller's own
     * frame. An earlier-sequenced argument that isn't independently
     * live afterward (e.g. foo(bar(), baz()) where bar()'s result is
     * never used again) was completely unrooted at exactly this
     * checkin -- found via a stress test forcing a real collection
     * through a 2-argument BUILTIN call first (push/chan_send/has/del,
     * expr.c; native_gen, native.c), then confirmed to be the same gap
     * here: nothing about it is specific to natives, since this
     * bracket's checkin runs before the callee is entered either way.
     * The argument-sequencing prelude built above is passed through so
     * wrap_safepoint splices it in ahead of the bracket. */
    char *result = wrap_safepoint(
        cg, e, sig->ret_slang ? ctype_of(cg, sig->ret_slang) : NULL,
        prelude.data, sb.data);
    /* Pop this call's own argument-temp contributions back off now
     * that wrap_safepoint has seen them; what remains
     * (cg->ambient_roots[0..ambient_mark)) is whatever an ENCLOSING
     * call's still-in-progress argument list pushed before this call
     * was itself generated as one of its arguments -- e.g.
     * outer(x, combine(xs, baz())): by the time combine(...) is
     * generated (as outer's arg1), outer's own loop has already
     * pushed x, and combine's own bracket (just built above) needed
     * x too -- which is exactly what's left after this pop. */
    cg->ambient_count = ambient_mark;
    return result;
}

/* recv.name(args) where recv is an arbitrary expression (EX_METHOD).
 *
 * gen_call may assume a method receiver is a plain identifier -- "never a
 * call/allocation of its own, so no ordering hazard, nothing to register".
 * None of that holds here: the receiver can be a call that allocates, and
 * it must run exactly once, before the arguments. So it is sequenced FIRST,
 * always (even with no arguments, unlike gen_call's `nargs > 1` rule), into
 * a temp that sequence_one also registers with liveness and pushes onto
 * cg->ambient_roots -- which is what keeps it alive across the arguments'
 * own safepoints. Slot 0 is the receiver; argument i is slot i + 1. */
/* A switch expression's value is fresh (expr_is_rc_fresh): an arm that is
 * not -- a payload binding, a local -- takes a reference here. Before, a
 * fresh arm (case 1 { mk() }) leaked, and the scrutinee could not be
 * released under an arm returning a piece of it. */
static char *switch_arm_owned(CG *cg, const char *t, char *v, Expr *arm) {
    if (expr_is_rc_fresh(arm))
        return v;
    char *ret = rc_store_retain(cg, t, "_sl_ra", 0);
    if (!ret[0] || (!type_is_rc_managed(cg, t) && !type_is_rc_value(cg, t)))
        return v;
    return xasprintf("({ %s _sl_ra = %s; %s_sl_ra; })", ctype_of(cg, t), v, ret);
}

char *gen_method(CG *cg, Expr *e) {
    const char *name = e->as.method.name;
    Expr *recv = e->as.method.recv;
    const char *recv_t = infer_type(cg, recv);
    StructDef *sd;
    int fld;
    FuncSig *sig = method_target(cg, recv_t, name, e->line, &sd, &fld);
    int argi = fld >= 0 ? 0 : 1; /* param 0 is the implicit self */

    int nargs = e->as.method.nargs;
    int seq_id = cg->tmp_id++;
    int ambient_mark = cg->ambient_count;
    StrBuf prelude;
    sb_init(&prelude);

    char *selfexpr = NULL;
    char *callee = NULL;
    /* A temporary receiver or argument (mk(1).total(mk(2))) is only
       borrowed by the method, like a plain call's (gen_call): released
       once it returns. Leaked before: 84000 blocks in method_recv_gc. */
    StrBuf rc_epilogue;
    sb_init(&rc_epilogue);
    if (fld >= 0) {
        char *rtmp = sequence_one(cg, seq_id, 0, ctype_of(cg, recv_t), recv_t,
                                  gen_expr(cg, recv), recv, &prelude);
        callee = xasprintf("((%s)%s%s)", rtmp, struct_access(cg, recv_t),
                           sanitize_ident(name));
        sb_append(&rc_epilogue, rc_tmp_release(cg, recv, recv_t, rtmp));
    } else {
        char *si = NULL, *ri = NULL;
        TypeWrap sw = type_wrap(sig->param_slang[0], &si);
        TypeWrap rw = type_wrap(recv_t, &ri);
        if (sw == TW_REF || sw == TW_REFMUT) {
            if (rw == TW_REF && sw == TW_REFMUT)
                cg_error(e->line,
                         "cannot call '&mut %s' method '%s' on a shared "
                         "reference of type %s",
                         si, name, recv_t);
            if (sw == TW_REFMUT) {
                const char *sref = expr_shared_ref_base(cg, recv);
                if (sref)
                    cg_error(e->line,
                             "cannot call '&mut %s' method '%s' through a "
                             "shared reference of type %s: declare the "
                             "reference as '&mut' or call a '&' method "
                             "instead",
                             si, name, sref);
            }
            if (rw == TW_NONE && expr_lvalue_for_borrow(recv)) {
                Expr un;
                memset(&un, 0, sizeof(un));
                un.kind = EX_UNARY;
                un.line = e->line;
                un.as.unary.op =
                    (sw == TW_REFMUT) ? (char *)"&mut" : (char *)"&";
                un.as.unary.operand = recv;
                un.inf_ty = sig->param_slang[0];
                selfexpr = sequence_one(cg, seq_id, 0,
                                        ctype_of(cg, sig->param_slang[0]),
                                        sig->param_slang[0],
                                        gen_expr(cg, &un), NULL, &prelude);
                if (type_has_gc_roots(cg, recv_t)) {
                    char *deref = xasprintf("(*(%s))", selfexpr);
                    expr_tmp_register(cg, recv, deref, recv_t);
                    ambient_push_value_roots(cg, deref, recv_t);
                }
            } else {
                if (sw == TW_REFMUT && rw == TW_NONE) {
                    Expr *cur = recv;
                    while (cur && cur->kind == EX_FIELD)
                        cur = cur->as.field.base;
                    if (cur && cur->kind == EX_INDEX)
                        index_borrow_refused(cg, cur, 1, e->line);
                }
                char *rtmp = sequence_one(cg, seq_id, 0, ctype_of(cg, recv_t),
                                          recv_t, gen_expr(cg, recv), recv,
                                          &prelude);
                sb_append(&rc_epilogue, rc_tmp_release(cg, recv, recv_t, rtmp));
                if (rw == TW_NONE)
                    selfexpr = xasprintf("(&(%s))", rtmp);
                else
                    selfexpr =
                        maybe_cast(cg, sig->param_slang[0], recv_t, rtmp);
            }
        } else {
            char *rtmp = sequence_one(cg, seq_id, 0, ctype_of(cg, recv_t),
                                      recv_t, gen_expr(cg, recv), recv,
                                      &prelude);
            selfexpr = maybe_cast(cg, sig->param_slang[0], recv_t, rtmp);
            sb_append(&rc_epilogue, rc_tmp_release(cg, recv, recv_t, rtmp));
        }
        free(si);
        free(ri);
    }

    char **names =
        (char **)xmalloc(sizeof(char *) * (size_t)(nargs > 0 ? nargs : 1));
    for (int i = 0; i < nargs; i++) {
        const char *pt = sig->param_slang[argi + i];
        const char *saved = expect_push(cg, pt);
        const char *at = infer_type(cg, e->as.method.args[i]);
        char *a = gen_expr(cg, e->as.method.args[i]);
        cg->expect = saved;
        names[i] = sequence_one(cg, seq_id, i + 1, ctype_of(cg, pt), pt,
                                maybe_cast(cg, pt, at, a),
                                e->as.method.args[i], &prelude);
        char *tw_in = NULL;
        TypeWrap tw = type_wrap(pt, &tw_in);
        free(tw_in);
        if (!sig->is_extern && tw != TW_OWN)
            sb_append(&rc_epilogue,
                      rc_tmp_release(cg, e->as.method.args[i], pt, names[i]));
    }

    StrBuf sb;
    sb_init(&sb);
    sb_append(&sb, callee ? callee
                          : sig->is_extern ? xasprintf("sl_x_%s", sig->name)
                                           : mangle_sig(sig));
    sb_putc(&sb, '(');
    if (selfexpr)
        sb_append(&sb, selfexpr);
    for (int i = 0; i < nargs; i++) {
        if (i || selfexpr)
            sb_append(&sb, ", ");
        sb_append(&sb, names[i]);
    }
    sb_putc(&sb, ')');
    move_consume(cg, e);
    if (rc_epilogue.len > 0) {
        int rid = cg->tmp_id++;
        char *wrapped =
            sig->ret_slang
                ? xasprintf("({ %s _sl_cr%d = %s; %s_sl_cr%d; })",
                            ctype_of(cg, sig->ret_slang), rid, sb.data,
                            rc_epilogue.data, rid)
                : xasprintf("({ %s; %s})", sb.data, rc_epilogue.data);
        sb_init(&sb);
        sb_append(&sb, wrapped);
    }

    char *result = wrap_safepoint(
        cg, e, sig->ret_slang ? ctype_of(cg, sig->ret_slang) : NULL,
        prelude.data, sb.data);
    cg->ambient_count = ambient_mark;
    return result;
}

/* Generate a map literal. With expect_k/expect_v (annotated case),
 * elements are checked/cast against those types instead of inferred. */
char *gen_maplit(CG *cg, Expr *e, const char *expect_k,
                        const char *expect_v) {
    char *kt, *vt;
    /* keys and values expect the map's key and value types, exactly as
     * infer_type's EX_MAPLIT gives them: {"a": none} against
     * map[str]opt[int] */
    const char *outer = cg->expect, *ek = outer, *ev = outer;
    if (outer && is_map(outer)) {
        char *mk, *mv;
        map_kv(outer, &mk, &mv);
        ek = mk;
        ev = mv;
    }
    if (expect_k) {
        kt = xstrdup(expect_k);
        vt = xstrdup(expect_v);
    } else {
        cg->expect = ek;
        kt = xstrdup(infer_type(cg, e->as.maplit.keys[0]));
        cg->expect = ev;
        vt = xstrdup(infer_type(cg, e->as.maplit.vals[0]));
        cg->expect = outer;
    }
    const char *kc = ctype_of(cg, kt);
    const char *vc = ctype_of(cg, vt);
    int kstr = is_str(kt);
    StrBuf sb;
    sb_init(&sb);
    sb_append(&sb, "({ sl_map *_sl_m = sl_map_new(sizeof(");
    sb_append(&sb, kc);
    sb_append(&sb, "), sizeof(");
    sb_append(&sb, vc);
    sb_append(&sb, xasprintf("), %d, %d, %d); ", kstr,
                             /* Same flag fix: interior pointers in value-
                              * struct keys/values must trace. */
                             elem_trace_flag(cg, kt), elem_trace_flag(cg, vt)));
    /* Each key/value is sequenced into its own temp, declared directly
     * in this outer ({ ... }) scope (not the old per-pair { ... }
     * block, which closed immediately after its own sl_map_put --
     * invisible to a LATER pair's own nested-call safepoint bracket
     * needing to reference an EARLIER pair's still-live key/value, the
     * same crash class gen_list's [mk_a(), mk_b()] hit; see
     * sequence_one's own comment). Registered/ambient-pushed
     * unconditionally (not just when >1 total slot, since sl_map_put
     * always needs an addressable &name regardless of pair count). */
    int ambient_mark = cg->ambient_count;
    /* _sl_m itself is ALSO pushed onto ambient, right after
     * ambient_mark is captured -- it's under construction (sl_map_
     * new'd but not yet populated) for the entire loop below, so a
     * nested call inside a LATER pair's own evaluation needs it
     * protected too, not just the pair values sequence_one already
     * registers. Pushed after ambient_mark (not before) specifically
     * so the restore at the end of the loop pops it along with
     * everything else -- _sl_m's own C-level scope is this function's
     * own ({ ... }) block, so leaving it on ambient past this point
     * would dangle for whatever generates next, the same stale-scope
     * bug already fixed elsewhere in this file. */
    ambient_root_push(cg, "_sl_m");
    int seq_id = cg->tmp_id++;
    for (int i = 0; i < e->as.maplit.npairs; i++) {
        cg->expect = ek;
        const char *kit = infer_type(cg, e->as.maplit.keys[i]);
        char *k = maybe_cast(cg, kt, kit, gen_expr(cg, e->as.maplit.keys[i]));
        char *kname = sequence_one(cg, seq_id, i * 2, kc, kt, k,
                                   e->as.maplit.keys[i], &sb);
        cg->expect = ev;
        const char *vit = infer_type(cg, e->as.maplit.vals[i]);
        char *v = maybe_cast(cg, vt, vit, gen_expr(cg, e->as.maplit.vals[i]));
        char *vname = sequence_one(cg, seq_id, i * 2 + 1, vc, vt, v,
                                   e->as.maplit.vals[i], &sb);
        if (codegen_get_mem_mode() == SL_MEM_MODE_TRITIER &&
            type_is_rc_managed(cg, kt) &&
            !expr_is_rc_fresh(e->as.maplit.keys[i])) {
            sb_append(&sb, xasprintf("%s((void *)%s); ", rc_retain_fn(kt), kname));
        }
        if (codegen_get_mem_mode() == SL_MEM_MODE_TRITIER &&
            type_is_rc_managed(cg, vt) &&
            !expr_is_rc_fresh(e->as.maplit.vals[i])) {
            sb_append(&sb, xasprintf("%s((void *)%s); ", rc_retain_fn(vt), vname));
        } else if (codegen_get_mem_mode() == SL_MEM_MODE_TRITIER &&
                   type_is_rc_value(cg, vt) &&
                   !expr_is_rc_fresh(e->as.maplit.vals[i])) {
            sb_append(&sb, rc_val_op_str(cg, vname, vt, 3));
        }
        sb_append(&sb,
                  xasprintf("sl_map_put(_sl_m, &%s, &%s); ", kname, vname));
    }
    cg->ambient_count = ambient_mark;
    cg->expect = outer;
    sb_append(&sb, "_sl_m; })");
    return sb.data;
}

char *gen_structlit(CG *cg, Expr *e) {
    const char *canon = infer_type(cg, e); /* validates fields too */
    StructDef *sd = struct_find_canon(cg, canon);
    const char *sc = mangle_struct(canon);
    /* stack_box asks for THIS literal, the `let`'s own initializer, to be
     * built by value. Take it and clear it: the literals nested in its
     * fields are ordinary values headed for pointer-typed fields, and
     * building one by value there is a C type error. */
    int boxed_here = cg->stack_box;
    cg->stack_box = 0;
    int arena_here = cg->arena_box;
    cg->arena_box = 0;
    int is_gc = sd->is_gc && !boxed_here;
    const char *dot = is_gc ? "->" : ".";
    /* Every field value is evaluated into its own temp first, and the
     * struct is allocated only after the last one, immediately before
     * the stores. The other order -- allocate, then evaluate each field
     * -- put the evaluations' safepoints between the allocation and the
     * stores: a minor collection there promoted the half-built struct
     * (it was rooted), and the young field values then stored into it
     * were old->young edges no write barrier saw, freed by the next
     * minor. Nothing can collect between sl_gc_alloc and the stores
     * below, so the struct is still young when its fields are set. The
     * temps are rooted for each other's safepoints by sequence_one. */
    StrBuf sb;
    sb_init(&sb);
    StrBuf stores;
    sb_init(&stores);
    sb_append(&sb, "({ ");
    int ambient_mark = cg->ambient_count;
    int seq_id = cg->tmp_id++;
    for (int j = 0; j < e->as.structlit.nfields; j++) {
        int fi = -1;
        for (int i = 0; i < sd->nfields; i++) {
            if (!strcmp(sd->fields[i], e->as.structlit.fields[j]))
                fi = i;
        }
        const char *saved = expect_push(cg, sd->ftypes[fi]);
        const char *vt = infer_type(cg, e->as.structlit.vals[j]);
        char *v = gen_expr(cg, e->as.structlit.vals[j]);
        cg->expect = saved;
        v = maybe_cast(cg, sd->ftypes[fi], vt, v);
        const char *fc = ctype_of(cg, sd->ftypes[fi]);
        char *vname = sequence_one(cg, seq_id, j, fc, sd->ftypes[fi], v,
                                   e->as.structlit.vals[j], &sb);
        if (codegen_get_mem_mode() == SL_MEM_MODE_TRITIER &&
            type_is_rc_managed(cg, sd->ftypes[fi]) &&
            !expr_is_rc_fresh(e->as.structlit.vals[j])) {
            sb_append(&stores, xasprintf("%s((void *)%s); ", rc_retain_fn(sd->ftypes[fi]), vname));
        } else if (codegen_get_mem_mode() == SL_MEM_MODE_TRITIER &&
                   type_is_rc_value(cg, sd->ftypes[fi]) &&
                   !expr_is_rc_fresh(e->as.structlit.vals[j])) {
            sb_append(&stores, rc_val_op_str(cg, vname, sd->ftypes[fi], 3));
        }
        sb_append(&stores,
                  xasprintf("_sl_s%s%s = %s; ",
                            dot, sanitize_ident(sd->fields[fi]), vname));
    }
    cg->ambient_count = ambient_mark;
    if (is_gc) {
        if (codegen_get_mem_mode() == SL_MEM_MODE_TRITIER) {
            if (arena_here) {
                sb_append(&sb,
                          xasprintf("%s *_sl_s = (%s *)sl_t2_arena_alloc(sl_task_arena(), sizeof(%s), %d); ",
                                    sc, sc, sc, sd->type_id));
            } else {
                unsigned rc_flags = sd->is_cyclic ? 2u /* SL_HDR_CYCLIC */ : 0u;
                sb_append(&sb,
                          xasprintf("%s *_sl_s = (%s *)sl_rc_alloc(sizeof(%s), %d, %u); ",
                                    sc, sc, sc, sd->type_id, rc_flags));
            }
        } else {
            const char *trace = struct_has_gc_fields(cg, sd)
                                     ? xasprintf("sl_gc_trace_%s", sc)
                                     : "NULL";
            sb_append(&sb,
                      xasprintf("%s *_sl_s = (%s *)sl_gc_alloc(sizeof(%s), %s); ",
                                sc, sc, sc, trace));
        }
    } else {
        /* A value struct holding GC pointers has named padding
         * (emit_value_body, program.c) that the stores below never write:
         * zeroed here, or it carries stale stack bytes that a container's
         * word scan reads as pointers. */
        int roots = 0;
        for (int i = 0; i < sd->nfields; i++)
            if (type_has_gc_roots(cg, sd->ftypes[i]))
                roots = 1;
        sb_append(&sb, roots && !sd->is_gc
                           ? xasprintf("%s _sl_s; memset(&_sl_s, 0, sizeof _sl_s); ", sc)
                           : xasprintf("%s _sl_s; ", sc));
    }
    if (stores.data)
        sb_append(&sb, stores.data);
    sb_append(&sb, "_sl_s; })");
    return sb.data;
}

/* The failure for a missing map key, which names the key when it is
 * text or an integer. */
char *map_miss_call(CG *cg, const char *k, const char *kname,
                    const char *at) {
    (void)cg;
    if (!strcmp(k, "str"))
        return xasprintf("sl_rt_map_miss_str(%s, %s)", kname, at);
    if (is_int(k))
        return xasprintf("sl_rt_map_miss_int((long long)%s, %d, %s)", kname,
                         !is_signed_int(k), at);
    return xasprintf("sl_rt_map_miss(%s)", at);
}

char *gen_index(CG *cg, Expr *e) {
    const char *bt = infer_type(cg, e->as.index.base);
    /* base and index would otherwise be embedded directly as sibling
     * call arguments, whose relative evaluation order C leaves
     * unspecified -- sequence them, base first (see sequence_one).
     * Applies uniformly to all 3 cases below, map included: if index
     * is itself a nested call, base's own pending/ambient protection
     * has to already be registered before index is generated, exactly
     * like every other multi-child site (see gen_call's comment on
     * this exact ordering requirement). */
    const char *bc = ctype_of(cg, bt);
    StrBuf prelude;
    sb_init(&prelude);
    int seq_id = cg->tmp_id++;
    int ambient_mark = cg->ambient_count;
    char *b = gen_expr(cg, e->as.index.base);
    b = sequence_one(cg, seq_id, 0, bc, bt, b, e->as.index.base, &prelude);

    if (is_map(bt)) {
        /* the index sequences at the map's own KEY ctype, not a fixed
         * "int" (Risk: str/other non-int key types) -- cast first
         * (same order gen_call uses: cast to the destination type,
         * then sequence the already-casted value), matching how a
         * map key of a narrower/wider numeric type would already need
         * casting regardless of this sequencing concern. */
        char *k, *v;
        map_kv(bt, &k, &v);
        const char *kc = ctype_of(cg, k);
        const char *vc = ctype_of(cg, v);
        const char *ikt = infer_type(cg, e->as.index.index);
        char *ix = maybe_cast(cg, k, ikt, gen_expr(cg, e->as.index.index));
        ix = sequence_one(cg, seq_id, 1, kc, k, ix, e->as.index.index,
                          &prelude);
        cg->ambient_count = ambient_mark;
        int id = cg->tmp_id++;
        char *at = panic_at(cg, e->line);
        char *miss = map_miss_call(cg, k, xasprintf("_sl_k%d", id), at);
        /* A temporary key (m["p" + to_str(i)]) is only looked up. */
        char *krel = rc_tmp_release(cg, e->as.index.index, k,
                                    xasprintf("_sl_k%d", id));
        if (krel[0])
            return xasprintf(
                "({ %s%s _sl_k%d = %s; void *_sl_p%d = sl_map_get(%s, "
                "&_sl_k%d); if (!_sl_p%d) %s; %s _sl_mv%d = "
                "*(%s *)(void *)_sl_p%d; %s_sl_mv%d; })",
                prelude.data, kc, id, ix, id, b, id, id, miss, vc, id, vc,
                id, krel, id);
        return xasprintf(
            "({ %s%s _sl_k%d = %s; void *_sl_p%d = sl_map_get(%s, "
            "&_sl_k%d); if (!_sl_p%d) %s; *(%s *)(void *)_sl_p%d; })",
            prelude.data, kc, id, ix, id, b, id, id, miss, vc, id);
    }
    char *i = gen_expr(cg, e->as.index.index);
    i = sequence_one(cg, seq_id, 1, map_type("int"), "int", i,
                     e->as.index.index, &prelude);
    cg->ambient_count = ambient_mark;
    if (is_bytes(bt)) {
        char *at = panic_at(cg, e->line);
        return xasprintf("({ %ssl_bytes_at(%s, %s, %s); })",
                         prelude.data, b, i, at);
    }
    if (is_wire(bt)) {
        char *at = panic_at(cg, e->line);
        return xasprintf("({ %ssl_wire_at(%s, %s, %s); })",
                         prelude.data, b, i, at);
    }
    char *elem = arr_elem(bt);
    const char *ec = ctype_of(cg, elem);
    char *at = panic_at(cg, e->line);
    return xasprintf(
        "({ %s(*(%s *)(void *)sl_arr_get(%s, %s, sizeof(%s), %s)); })",
        prelude.data, ec, b, i, ec, at);
}

/* No element of a container can be borrowed. A map value and a byte of
 * bytes or wire are read out as copies, with no address. A list element
 * has one, but no reference into a list's storage is sound: lists are
 * shared by reference (`let qs = ps;` aliases), so a push through any
 * alias can move the storage under the borrow, and the collector does
 * not count a `&` as a root, so the old storage can be freed while the
 * reference lives. So the borrow is refused with the way out, instead of
 * reaching the C compiler ("cannot take the address of an rvalue"). */
void index_borrow_refused(CG *cg, Expr *e, int mut, int line) {
    const char *bt = infer_type(cg, e->as.index.base);
    const char *how = mut ? "&mut" : "&";
    if (is_arr(bt)) {
        if (mut)
            cg_error(line,
                     "cannot borrow an element of a list with &mut: copy it "
                     "out, change the copy, and store it back (`let v = "
                     "xs[i]; f(&mut v); xs[i] = v;`), or store a field "
                     "directly (`xs[i].f = v`)");
        cg_error(line,
                 "cannot borrow an element of a list with &: copy it to a "
                 "local first (`let v = xs[i];`) and borrow that");
    }
    cg_error(line,
             "cannot borrow an element of a %s with %s: copy it to a local "
             "first (`let v = ...;`) and borrow that",
             is_map(bt) ? "map" : bt, how);
}

char *gen_slice(CG *cg, Expr *e) {
    const char *bt = infer_type(cg, e->as.slice.base);
    const char *bc = ctype_of(cg, bt);
    /* base, start, and end would otherwise be embedded directly as
     * sibling call arguments (base always, start/end when both
     * given), whose relative evaluation order C leaves unspecified --
     * sequence base into its own named temp first and register it
     * immediately (see sequence_one/gen_call's comment), since start
     * or end may themselves be a nested call needing base's value
     * protected across their own execution. */
    StrBuf prelude;
    sb_init(&prelude);
    int ambient_mark = cg->ambient_count;
    int id = cg->tmp_id++;
    char *base_name = xasprintf("_sl_b%d", id);
    sb_append(&prelude,
              xasprintf("%s %s = %s; ", bc, base_name,
                        gen_expr(cg, e->as.slice.base)));
    expr_tmp_register(cg, e->as.slice.base, base_name, bt);
    ambient_root_push(cg, base_name);

    char *start = e->as.slice.start ? gen_expr(cg, e->as.slice.start)
                                    : xstrdup("0");
    char *end = e->as.slice.end
                    ? gen_expr(cg, e->as.slice.end)
                    : is_wire(bt) ? xasprintf("%s.len", base_name)
                                  : xasprintf("%s->len", base_name);
    if (e->as.slice.inclusive)
        end = xasprintf("(%s + 1)", end);
    int seq_id = cg->tmp_id++;
    start = sequence_one(cg, seq_id, 0, map_type("int"), "int", start,
                         e->as.slice.start, &prelude);
    end = sequence_one(cg, seq_id, 1, map_type("int"), "int", end,
                       e->as.slice.end, &prelude);
    cg->ambient_count = ambient_mark;
    return xasprintf("({ %s%s(%s, %s, %s); })", prelude.data,
                     is_bytes(bt)  ? "sl_bytes_slice"
                     : is_wire(bt) ? "sl_wire_slice"
                                   : "sl_arr_slice",
                     base_name, start, end);
}

/* A number, bool or string literal, or a negated number literal. */
static int is_const_literal(Expr *e) {
    if (e->kind == EX_UNARY)
        e = e->as.unary.operand;
    return e->kind == EX_INT || e->kind == EX_FLOAT || e->kind == EX_BOOL ||
           e->kind == EX_STRING;
}

char *gen_list(CG *cg, Expr *e, const char *expect_elem) {
    /* elements expect the ELEMENT type, exactly as infer_type's EX_LIST
     * gives it them: `none` in [some(1), none] against [opt[int]] */
    const char *outer = cg->expect;
    if (outer && is_arr(outer))
        cg->expect = arr_elem(outer);
    const char *t0 =
        expect_elem ? expect_elem : infer_type(cg, e->as.list.elems[0]);
    const char *ec = ctype_of(cg, t0);
    int n = e->as.list.nelems;
    /* elements would otherwise be embedded directly in one aggregate
     * initializer ({el0, el1, ...}), whose relative evaluation order
     * C leaves unspecified -- sequence them, same as every other
     * multi-child site in this file. Generated and sequenced one at a
     * time (not all-generated-then-sequenced): a later element that's
     * itself a nested call needs an earlier element's temp to already
     * be registered by the time it's generated (see gen_call's own
     * comment on this exact ordering requirement -- [mk_a(), mk_b()]
     * is exactly this file's own version of foo(bar(), baz())). */
    char **names = (char **)xmalloc(sizeof(char *) * (size_t)(n > 0 ? n : 1));
    StrBuf prelude;
    sb_init(&prelude);
    int seq_id = n > 1 ? cg->tmp_id++ : -1;
    int ambient_mark = cg->ambient_count;
    for (int i = 0; i < n; i++) {
        const char *ti = infer_type(cg, e->as.list.elems[i]);
        char *el = gen_expr(cg, e->as.list.elems[i]);
        el = maybe_cast(cg, t0, ti, el);
        /* A constant has no evaluation order to keep: it goes straight
         * into the initializer, so a table of numbers is not one C
         * temporary per cell. */
        names[i] = sequence_one(cg, is_const_literal(e->as.list.elems[i]) ? -1 : seq_id,
                                i, ec, t0, el, e->as.list.elems[i], &prelude);
    }
    cg->ambient_count = ambient_mark;
    cg->expect = outer;

    StrBuf sb;
    sb_init(&sb);
    sb_append(&sb, "({ ");
    sb_append(&sb, prelude.data);
    sb_append(&sb, ec);
    sb_append(&sb, " _sl_e[] = {");
    for (int i = 0; i < n; i++) {
        if (i)
            sb_append(&sb, ", ");
        if (codegen_get_mem_mode() == SL_MEM_MODE_TRITIER &&
            type_is_rc_managed(cg, t0) &&
            !expr_is_rc_fresh(e->as.list.elems[i])) {
            sb_append(&sb, xasprintf("({ %s _sl_le = %s; %s((void *)_sl_le); _sl_le; })",
                                     ec, names[i], rc_retain_fn(t0)));
        } else if (codegen_get_mem_mode() == SL_MEM_MODE_TRITIER &&
                   type_is_rc_value(cg, t0) &&
                   !expr_is_rc_fresh(e->as.list.elems[i])) {
            sb_append(&sb, xasprintf("({ %s _sl_le = %s; %s_sl_le; })",
                                     ec, names[i], rc_val_op_str(cg, "_sl_le", t0, 3)));
        } else {
            sb_append(&sb, names[i]);
        }
    }
    sb_append(&sb, "}; sl_arr_from(_sl_e, ");
    sb_append(&sb, xasprintf("%d", e->as.list.nelems));
    sb_append(&sb, ", sizeof(");
    sb_append(&sb, ec);
    /* elem flag must cover value structs with interior GC pointers
     * (type_has_gc_roots), not just bare GC pointers. */
    sb_append(&sb, xasprintf("), %d); })", elem_trace_flag(cg, t0)));
    return sb.data;
}

/* `f().x`, `f()[i]`, `f()[a..b]`: a read out of a temporary. The base is
 * held in a C temp while the read runs and released after; a result that
 * is itself RC is retained first, so it outlives the base (expr_is_rc_fresh
 * reports such a read as fresh: it now carries its own reference). */
static char *gen_read_of_tmp(CG *cg, Expr *e, Expr *base) {
    const char *bt = infer_type(cg, base);
    const char *rt = infer_type(cg, e);
    char *tn = xasprintf("_sl_rb%d", cg->tmp_id++);
    char *pre = xasprintf("%s %s = %s; ", ctype_of(cg, bt), tn,
                          gen_expr(cg, base));
    base->c_tmp = tn;
    char *r = gen_expr(cg, e);
    base->c_tmp = NULL;
    int id = cg->tmp_id++;
    char *rn = xasprintf("_sl_rr%d", id);
    return xasprintf("({ %s%s %s = %s; %s%s%s; })", pre, ctype_of(cg, rt),
                     rn, r,
                     rc_store_retain(cg, rt, rn, e->kind == EX_SLICE),
                     rc_tmp_release(cg, base, bt, tn), rn);
}

char *gen_expr(CG *cg, Expr *e) {
    if (e->c_tmp)
        return xstrdup(e->c_tmp);
    {
        Expr *base = e->kind == EX_FIELD   ? e->as.field.base
                     : e->kind == EX_INDEX ? e->as.index.base
                     : e->kind == EX_SLICE ? e->as.slice.base
                                           : NULL;
        if (base && !base->c_tmp && rc_is_tmp(cg, base, infer_type(cg, base)))
            return gen_read_of_tmp(cg, e, base);
    }
    switch (e->kind) {
    case EX_INT:
        /* Above i64 the stored value is a bit pattern; print it back as
         * the unsigned constant it came from so C sees the same number. */
        if (e->as.int_lit.big_u64)
            return xasprintf("%lluULL",
                             (unsigned long long)e->as.int_lit.value);
        return xasprintf("%lld", e->as.int_lit.value);
    case EX_FLOAT:
        return gen_float_literal(e->as.float_lit.value);
    case EX_STRING:
        return c_string_literal(e->as.str_lit.value);
    case EX_BYTES:
        /* An empty literal is one shared static, not two allocations per
           evaluation; runtime sl_bytes_empty says why sharing is safe. */
        if (e->as.bytes_lit.len == 0)
            return xstrdup("(&sl_bytes_empty)");
        return xasprintf("sl_bytes_new((const unsigned char *)%s, %lld)",
                         c_bytes_literal(e->as.bytes_lit.data,
                                         e->as.bytes_lit.len),
                         e->as.bytes_lit.len);
    case EX_BOOL:
        return xstrdup(e->as.bool_lit.value ? "true" : "false");
    case EX_IDENT:
        if (!strcmp(e->as.ident.name, "none")) {
            if (!cg->expect || !is_opt(cg->expect))
                cg_error(e->line, "cannot infer the type of 'none'");
            /* An opt is a value ({ has, v }): `none` allocates nothing
             * and is no safepoint. */
            return xasprintf("((%s){ .has = false })",
                             ctype_of(cg, cg->expect));
        }
        if (generic_fn_value(cg, e))
            return mangle_sig((FuncSig *)e->as.ident.gsig);
        if (!strcmp(e->as.ident.name, "nullptr"))
            return xstrdup("((void *)0)");
        return gen_ident_name(cg, e->as.ident.name, e->line);
    case EX_UNARY: {
        /* Generational barrier for interior `&mut` (see
         * runtime/GENERATIONAL_GC_HANDOFF.md, "Resolved: interior
         * &mut references"): remember the container now, before the
         * address-of folds it into a bare pointer. */
        if (!strcmp(e->as.unary.op, "&mut")) {
            Expr *op = e->as.unary.operand;
            /* Dotted field path: the parser folds `a.b` into a single
             * qualified EX_IDENT ("a.b"), not an EX_FIELD node -- but it
             * is still an interior mutable reference into a GC container
             * and needs the same creation-site barrier. Split it the
             * same way gen_ident_name does. */
            if (op->kind == EX_IDENT) {
                char *left, *right;
                if (split_dotted(op->as.ident.name, &left, &right) &&
                    !import_try(cg, left)) {
                    const char *bt = infer_ident_name(cg, left, e->line);
                    StructDef *sd = struct_of_type(cg, bt);
                    if (sd) {
                        int fi = -1;
                        for (int i = 0; i < sd->nfields; i++) {
                            if (!strcmp(sd->fields[i], right)) {
                                fi = i;
                                break;
                            }
                        }
                        if (fi >= 0) {
                            char *binner;
                            int bboxed = type_wrap(bt, &binner) == TW_GC;
                            if (!bboxed && struct_type_is_gc(cg, bt) &&
                                type_has_gc_roots(cg, sd->ftypes[fi])) {
                                char *b = gen_ident_name(cg, left, e->line);
                                char *o = xasprintf(
                                    "((%s)%s%s)", b, struct_access(cg, bt),
                                    sanitize_ident(right));
                                return xasprintf(
                                    "({ sl_rt_preempt_disable(); sl_gc_remember((void *)(%s)); sl_rt_preempt_enable(); (&(%s)); })",
                                    b, o);
                            }
                        }
                    }
                }
            }
            if (op->kind == EX_FIELD) {
                const char *bt = infer_type(cg, op->as.field.base);
                char *binner;
                int bboxed = type_wrap(bt, &binner) == TW_GC;
                if (!bboxed && struct_type_is_gc(cg, bt)) {
                    char *b = gen_expr(cg, op->as.field.base);
                    char *o = xasprintf(
                        "((%s)%s%s)", b, struct_access(cg, bt),
                        sanitize_ident(op->as.field.name));
                    /* Own preempt bracket: sl_gc_remember mallocs/reads
                     * TLS; this is an inline expression site with no
                     * surrounding runtime bracket. */
                    return xasprintf(
                        "({ sl_rt_preempt_disable(); sl_gc_remember((void *)(%s)); sl_rt_preempt_enable(); (&(%s)); })",
                        b, o);
                }
            }
        }
        if ((!strcmp(e->as.unary.op, "&") || !strcmp(e->as.unary.op, "&mut")) &&
            e->as.unary.operand->kind == EX_INDEX)
            index_borrow_refused(cg, e->as.unary.operand,
                                 !strcmp(e->as.unary.op, "&mut"), e->line);
        char *o = gen_expr(cg, e->as.unary.operand);
        /* keep narrow-int wrap semantics across unary minus */
        if (!strcmp(e->as.unary.op, "-") && is_int(infer_type(cg, e)))
            return xasprintf("((%s)(-(%s)))", map_type(infer_type(cg, e)),
                             o);
        if (!strcmp(e->as.unary.op, "&") || !strcmp(e->as.unary.op, "&mut"))
            return xasprintf("(&(%s))", o);
        if (!strcmp(e->as.unary.op, "*"))
            return xasprintf("(*(%s))", o);
        return xasprintf("(%s%s)", e->as.unary.op, o);
    }
    case EX_CAST: {
        char *o = gen_expr(cg, e->as.cast.operand);
        return xasprintf("((%s)(%s))", map_type(e->as.cast.ty), o);
    }
    case EX_INDEX:
        return gen_index(cg, e);
    case EX_SLICE:
        return gen_slice(cg, e);
    case EX_LIST:
        if (e->as.list.nelems == 0) {
            /* typed by infer_type from the expected type; errors there
             * if there was none. Same elem_is_ptr fix as gen_list: use
             * type_has_gc_roots so [ValueStruct] empties trace. */
            const char *lt = infer_type(cg, e);
            char *elem = arr_elem(lt);
            return xasprintf("sl_arr_new(sizeof(%s), %d)", ctype_of(cg, elem),
                             elem_trace_flag(cg, elem));
        }
        return gen_list(cg, e, NULL);
    case EX_MAPLIT:
        if (e->as.maplit.npairs == 0) {
            /* typed like an empty list, from the expected type; same
             * flags as the annotated `let m: map[k]v = {}` */
            char *k, *v;
            map_kv(infer_type(cg, e), &k, &v);
            return xasprintf("sl_map_new(sizeof(%s), sizeof(%s), %d, %d, %d)",
                             ctype_of(cg, k), ctype_of(cg, v), is_str(k),
                             elem_trace_flag(cg, k),
                             elem_trace_flag(cg, v));
        }
        return gen_maplit(cg, e, NULL, NULL);
    case EX_FIELD: {
        char *b = gen_expr(cg, e->as.field.base);
        const char *bt = infer_type(cg, e->as.field.base);
        return xasprintf("(%s)%s%s", b, struct_access(cg, bt),
                         sanitize_ident(e->as.field.name));
    }
    case EX_STRUCTLIT:
        return gen_structlit(cg, e);
    case EX_BINARY: {
        const char *op = e->as.binary.op;
        const char *lt = infer_type(cg, e->as.binary.lhs);

        if (!strcmp(op, "??")) {
            int id = cg->tmp_id++;
            char *a = gen_expr(cg, e->as.binary.lhs);
            /* lhs is sequenced into _sl_qN before rhs is generated
             * (already true, for Risk 1: rhs must never re-observe a
             * partially-evaluated lhs) -- but _sl_qN was never
             * registered, so if rhs is itself a nested call, its own
             * safepoint bracket had no way to protect _sl_qN across
             * its execution (lt is always opt/result here, always a
             * GC pointer, so this is a real gap, not a theoretical
             * one). Registered + ambient-pushed the same way
             * sequence_one would, then explicitly popped before
             * returning: _sl_qN is scoped to this ({ ... }) block
             * alone, so leaving it on ambient past this point would
             * dangle for whatever generates next. */
            int ambient_mark = cg->ambient_count;
            char *qname = xasprintf("_sl_q%d", id);
            if (type_has_gc_roots(cg, lt)) {
                expr_tmp_register(cg, e->as.binary.lhs, qname, lt);
                ambient_push_value_roots(cg, qname, lt);
            }
            if (is_opt(lt)) {
                char *inner = opt_inner(lt);
                const char *oc = ctype_of(cg, lt);
                const char *ic = ctype_of(cg, inner);
                const char *saved = expect_push(cg, inner);
                const char *rt = infer_type(cg, e->as.binary.rhs);
                char *b = gen_expr(cg, e->as.binary.rhs);
                cg->expect = saved;
                b = maybe_cast(cg, inner, rt, b);
                cg->ambient_count = ambient_mark;
                if (codegen_get_mem_mode() == SL_MEM_MODE_TRITIER &&
                    (type_is_rc_managed(cg, inner) || type_is_rc_value(cg, inner))) {
                    char *lh_ret = "";
                    char *rh_ret = "";
                    if (!expr_is_rc_fresh(e->as.binary.lhs)) {
                        lh_ret = type_is_rc_managed(cg, inner)
                            ? xasprintf("%s((void *)_sl_qr%d); ", rc_retain_fn(inner), id)
                            : rc_val_op_str(cg, xasprintf("_sl_qr%d", id), inner, 3);
                    }
                    if (!expr_is_rc_fresh(e->as.binary.rhs)) {
                        rh_ret = type_is_rc_managed(cg, inner)
                            ? xasprintf("%s((void *)_sl_qr%d); ", rc_retain_fn(inner), id)
                            : rc_val_op_str(cg, xasprintf("_sl_qr%d", id), inner, 3);
                    }
                    return xasprintf(
                        "({ %s %s = %s; %s _sl_qr%d; "
                        "if (%s.has) { _sl_qr%d = %s.v; %s} "
                        "else { _sl_qr%d = (%s)(%s); %s} _sl_qr%d; })",
                        oc, qname, a, ic, id,
                        qname, id, qname, lh_ret,
                        id, ic, b, rh_ret, id);
                }
                return xasprintf(
                    "({ %s %s = %s; "
                    "(%s.has ? %s.v : (%s)(%s)); })",
                    oc, qname, a, qname, qname, ic, b);
            }
            char *tv, *tev;
            result_te(lt, &tv, &tev);
            const char *oc = ctype_of(cg, lt);
            const char *ic = ctype_of(cg, tv);
            const char *acc = res_access(cg, lt);
            const char *saved = expect_push(cg, tv);
            const char *rt = infer_type(cg, e->as.binary.rhs);
            char *b = gen_expr(cg, e->as.binary.rhs);
            cg->expect = saved;
            b = maybe_cast(cg, tv, rt, b);
            cg->ambient_count = ambient_mark;
            if (codegen_get_mem_mode() == SL_MEM_MODE_TRITIER &&
                (type_is_rc_managed(cg, tv) || type_is_rc_value(cg, tv) ||
                 (expr_is_rc_fresh(e->as.binary.lhs) &&
                  (type_is_rc_managed(cg, tev) || type_is_rc_value(cg, tev))))) {
                char *lh_ret = "";
                char *rh_ret = "";
                char *err_rel = "";
                if (!expr_is_rc_fresh(e->as.binary.lhs)) {
                    if (type_is_rc_managed(cg, tv))
                        lh_ret = xasprintf("%s((void *)_sl_qr%d); ", rc_retain_fn(tv), id);
                    else if (type_is_rc_value(cg, tv))
                        lh_ret = rc_val_op_str(cg, xasprintf("_sl_qr%d", id), tv, 3);
                } else {
                    if (type_is_rc_managed(cg, tev))
                        err_rel = xasprintf("%s((void *)(%s%se)); ", rc_release_fn(tev), qname, acc);
                    else if (type_is_rc_value(cg, tev))
                        err_rel = rc_val_op_str(cg, xasprintf("%s%se", qname, acc), tev, 0);
                }
                if (!expr_is_rc_fresh(e->as.binary.rhs)) {
                    if (type_is_rc_managed(cg, tv))
                        rh_ret = xasprintf("%s((void *)_sl_qr%d); ", rc_retain_fn(tv), id);
                    else if (type_is_rc_value(cg, tv))
                        rh_ret = rc_val_op_str(cg, xasprintf("_sl_qr%d", id), tv, 3);
                }
                return xasprintf(
                    "({ %s %s = %s; %s _sl_qr%d; "
                    "if (%s%sok) { _sl_qr%d = %s%sv; %s} "
                    "else { %s_sl_qr%d = (%s)(%s); %s} _sl_qr%d; })",
                    oc, qname, a, ic, id,
                    qname, acc, id, qname, acc, lh_ret,
                    err_rel, id, ic, b, rh_ret, id);
            }
            return xasprintf(
                "({ %s %s = %s; "
                "(%s%sok ? %s%sv : (%s)(%s)); })",
                oc, qname, a, qname, acc, qname, acc, ic, b);
        }

        const char *rt = infer_type(cg, e->as.binary.rhs);
        if (!strcmp(op, "&&") || !strcmp(op, "||")) {
            char *a = gen_expr(cg, e->as.binary.lhs);
            char *b = gen_expr(cg, e->as.binary.rhs);
            return xasprintf("(%s %s %s)", a, op, b);
        }
        if (!strcmp(op, "==") || !strcmp(op, "!=") || !strcmp(op, "<") ||
            !strcmp(op, "<=") || !strcmp(op, ">") || !strcmp(op, ">="))
            return gen_comparison(cg, e, lt, rt);
        if (!strcmp(op, "+") && (is_str(lt) || is_str(rt) || is_fault(lt) ||
                                 is_fault(rt) ||
                                 (is_enum(cg, lt) && !is_tagged_enum(cg, lt)) ||
                                 (is_enum(cg, rt) && !is_tagged_enum(cg, rt))))
            return gen_string_concat(cg, e, lt, rt);
        /* bytes and list concatenation sequence their operands for the
         * same two reasons gen_string_concat above does, and skipping it
         * here was a real bug, not a missing nicety:
         *
         *   1. Embedded directly as sibling arguments, C leaves their
         *      relative evaluation order unspecified, while Tier 10's
         *      liveness pass assumes left to right.
         *   2. More seriously, when the RIGHT operand contains a call,
         *      liveness marks the LEFT one live across it and
         *      wrap_safepoint then looks for the temp holding it. With
         *      no temp registered there was nothing to root, and
         *      `b"a" + b"b" + f()` died on "internal error:
         *      liveness-pending value has no registered temp" -- a
         *      compiler crash on ordinary protocol-building code.
         *
         * Generated and sequenced one at a time, not both-then-sequence:
         * a nested call in the right operand needs the left one's temp
         * to exist already. */
        if (!strcmp(op, "+") && is_bytes(lt) && is_bytes(rt)) {
            const char *bc = ctype_of(cg, "bytes");
            StrBuf prelude;
            sb_init(&prelude);
            int seq_id = cg->tmp_id++;
            int ambient_mark = cg->ambient_count;
            char *a = gen_expr(cg, e->as.binary.lhs);
            a = sequence_one(cg, seq_id, 0, bc, "bytes", a,
                             e->as.binary.lhs, &prelude);
            char *b = gen_expr(cg, e->as.binary.rhs);
            b = sequence_one(cg, seq_id, 1, bc, "bytes", b,
                             e->as.binary.rhs, &prelude);
            cg->ambient_count = ambient_mark;
            /* A temporary operand (f() + b) is only read. */
            char *rel = xasprintf(
                "%s%s", rc_tmp_release(cg, e->as.binary.lhs, "bytes", a),
                rc_tmp_release(cg, e->as.binary.rhs, "bytes", b));
            if (rel[0])
                return xasprintf("({ %s%s _sl_bc = sl_bytes_concat(%s, %s); "
                                 "%s_sl_bc; })",
                                 prelude.data, bc, a, b, rel);
            return xasprintf("({ %ssl_bytes_concat(%s, %s); })",
                             prelude.data, a, b);
        }
        if (!strcmp(op, "+") && is_arr(lt) && is_arr(rt)) {
            const char *ac = ctype_of(cg, lt);
            StrBuf prelude;
            sb_init(&prelude);
            int seq_id = cg->tmp_id++;
            int ambient_mark = cg->ambient_count;
            char *a = gen_expr(cg, e->as.binary.lhs);
            a = sequence_one(cg, seq_id, 0, ac, lt, a,
                             e->as.binary.lhs, &prelude);
            char *b = gen_expr(cg, e->as.binary.rhs);
            b = sequence_one(cg, seq_id, 1, ac, lt, b,
                             e->as.binary.rhs, &prelude);
            cg->ambient_count = ambient_mark;
            /* The result takes its own reference to every element
               (sl_arr_concat); a temporary operand (xs[1..3] + ys) is
               only read. */
            char *rel = xasprintf(
                "%s%s", rc_tmp_release(cg, e->as.binary.lhs, lt, a),
                rc_tmp_release(cg, e->as.binary.rhs, rt, b));
            if (rel[0])
                return xasprintf("({ %ssl_arr *_sl_ac = sl_arr_concat(%s, %s); "
                                 "%s_sl_ac; })",
                                 prelude.data, a, b, rel);
            return xasprintf("({ %ssl_arr_concat(%s, %s); })",
                             prelude.data, a, b);
        }
        if ((!strcmp(op, "+") || !strcmp(op, "-")) &&
            ((type_is_raw_ptr(lt) && is_int(rt)) ||
             (!strcmp(op, "+") && is_int(lt) && type_is_raw_ptr(rt)))) {
            char *a = gen_expr(cg, e->as.binary.lhs);
            char *b = gen_expr(cg, e->as.binary.rhs);
            return xasprintf("(%s %s %s)", a, op, b);
        }
        if (!strcmp(op, "+") || !strcmp(op, "-") || !strcmp(op, "*") ||
            !strcmp(op, "/"))
            return gen_numeric_binary(cg, e, promote(lt, rt));
        /* '%' */
        return gen_numeric_binary(cg, e, promote(lt, rt));
    }
    case EX_CALL:
        return gen_call(cg, e);
    case EX_METHOD:
        return gen_method(cg, e);
    case EX_SPAWN: {
        Expr *call = e->as.spawn.call;
        const char *name = call->as.call.name;
        const char *sft = spawn_fn_type(cg, call);
        FuncSig *sig = spawn_target(cg, call, e->line);
        int nargs = call->as.call.nargs;
        SpawnShape *shape = sft ? spawn_shape_for_fn(cg, sft)
                                : spawn_shape_for(cg, sig);
        int id = cg->tmp_id++;
        StrBuf prelude;
        sb_init(&prelude);
        int ambient_mark = cg->ambient_count;
        sb_append(&prelude, xasprintf(
            "%s _sl_sa%d; "
            "_sl_sa%d.join = %s(sizeof(%s), %d); ",
            shape->sname, id, id,
            e->as.spawn.joined ? "sl_join_new_inline" : "sl_join_new",
            ctype_of(cg, sig->ret_slang),
            /* Same flag fix: join[ValueStruct] interior pointers. */
            elem_trace_flag(cg, sig->ret_slang)));
        if (sft)
            sb_append(&prelude,
                      xasprintf("_sl_sa%d.fn = %s; ", id,
                                call->as.call.callee
                                    ? gen_expr(cg, call->as.call.callee)
                                    : gen_ident_name(cg, name, e->line)));
        ambient_root_push(cg, xasprintf("_sl_sa%d.join", id));
        for (int i = 0; i < nargs; i++) {
            const char *saved = expect_push(cg, sig->param_slang[i]);
            const char *at = infer_type(cg, call->as.call.args[i]);
            cg->expect = saved;
            if (!value_assignable(sig->param_slang[i], call->as.call.args[i],
                                  at))
                cg_error(e->line,
                         "argument %d of '%s': cannot pass %s where "
                         "%s expected",
                         i + 1, name, at, sig->param_slang[i]);
            char *a = gen_expr(cg, call->as.call.args[i]);
            a = maybe_cast(cg, sig->param_slang[i], at, a);
            sb_append(&prelude, xasprintf("_sl_sa%d.a%d = %s; ", id, i, a));
            {
                char *sa = xasprintf("_sl_sa%d.a%d", id, i);
                sb_append(&prelude, rc_publish(cg, sig->param_slang[i], sa));
                sb_append(&prelude,
                          rc_store_retain(cg, sig->param_slang[i], sa,
                                          expr_is_rc_fresh(call->as.call.args[i])));
            }
            ambient_push_value_roots(cg, xasprintf("_sl_sa%d.a%d", id, i),
                                     sig->param_slang[i]);
            /* A later argument with a call has this one live across it
             * (liveness pends the argument expression); its value is in
             * the spawn-args field, so that is the temp to root. Without
             * it `spawn f(mk(), mk())` died on "liveness-pending value
             * has no registered temp". */
            if (type_has_gc_roots(cg, sig->param_slang[i]))
                expr_tmp_register(cg, call->as.call.args[i],
                                  xasprintf("_sl_sa%d.a%d", id, i),
                                  sig->param_slang[i]);
        }
        move_consume(cg, call);
        /* A joined spawn (the spawner's next act is join_wait on it) runs
         * in place, on this task, inside sl_protect_run: the same join,
         * done or failed by the time join_wait reads it, without a task
         * of its own. Its args stay in this frame, rooted by the
         * safepoint below for as long as the call runs. */
        char *spawn_loc = spawn_loc_literal(NULL, e->line,
                                            sft ? "<fn>" : name);
        /* A task of its own holds a reference to its join until it has
           finished it (released by the spawn trampoline, or by sl_rt_fail
           when it panics), so dropping the handle early is safe. */
        const char *task_ref =
            codegen_get_mem_mode() == SL_MEM_MODE_TRITIER
                ? xasprintf("sl_retain((void *)_sl_sa%d.join); ", id)
                : "";
        char *inner = e->as.spawn.joined
            ? xasprintf("({ sl_protect_run(%s_inline, &_sl_sa%d, _sl_sa%d.join); "
                        "_sl_sa%d.join; })",
                        shape->tname, id, id, id)
            : xasprintf(
                  "({ %ssl_rt_active_spawns_inc(); "
                  "sl_task_submit_copy(%s_entry, &_sl_sa%d, sizeof(_sl_sa%d), "
                  "sl_gc_trace_%s, %s); "
                  "_sl_sa%d.join; })",
                  task_ref, shape->tname, id, id, shape->sname, spawn_loc, id);
        char *result = wrap_safepoint(cg, e, "sl_join *", prelude.data, inner);
        cg->ambient_count = ambient_mark;
        return result;
    }
    case EX_SWITCH: {
        /* A ({ ... }) statement-expression: the scrutinee runs once
         * into a temp; an if-ladder over the arms assigns the result
         * temp. Labels are validated literals (see infer_type), so
         * int/bool/enum compare with == and str with !strcmp.
         *
         * Deliberately NO ambient root for the scrutinee temp (unlike
         * ??'s _sl_qN): every read of it sits in the if-ladder
         * conditions, which are pure comparisons with no calls, and
         * the last one runs before any arm body does. By the time an
         * allocating call executes, the temp is dead -- rooting it
         * would only fatten every enclosing bracket for nothing. */
        const char *st = infer_type(cg, e->as.switch_expr.scrut);
        const char *t = e->as.switch_expr.resolved
                            ? e->as.switch_expr.resolved
                            : infer_type(cg, e);
        int kind = switch_kind(cg, st);
        if (!kind)
            cg_error(e->line,
                     "switch scrutinee must be an integer, bool, str, or "
                     "enum (got %s)",
                     st);
        int id = cg->tmp_id++;
        char *sv = gen_expr(cg, e->as.switch_expr.scrut);
        char *svname = xasprintf("_sl_sv%d", id);
        char *tname = xasprintf("_sl_sw%d", id);
        StrBuf b;
        sb_init(&b);
        /* The result temp is zero-initialized: an exhaustive enum
         * switch without `default` assigns on every path the
         * language admits, but the C compiler cannot see that, and
         * -Wsometimes-uninitialized would otherwise fire on exactly
         * the programs exhaustiveness checking exists to bless. NULL
         * for GC-pointer types, 0 for everything else -- both safe
         * precisely because the path is unreachable. */
        sb_append(&b, xasprintf("({ %s %s = %s; %s %s = {0}; ",
                                ctype_of(cg, st), svname, sv,
                                ctype_of(cg, t), tname));
        int tagged = is_tagged_enum(cg, st);
        EnumDef *ed = tagged ? enum_find_canon(cg, st) : NULL;
        for (int i = 0; i < e->as.switch_expr.ncases; i++) {
            SwitchExprCase *sc = &e->as.switch_expr.cases[i];
            sb_append(&b, i ? "else " : "");
            sb_append(&b, "if (");
            for (int j = 0; j < sc->nvals; j++) {
                Expr *lb = sc->vals[j];
                if (j)
                    sb_append(&b, " || ");
                if (kind == 3)
                    sb_append(&b, xasprintf(
                                      "!strcmp(%s, %s)", svname,
                                      c_string_literal(lb->as.str_lit.value)));
                else if (tagged)
                    sb_append(&b, xasprintf("%s.tag == %s", svname,
                                            switch_label_c_const(lb)));
                else
                    sb_append(&b, xasprintf("%s == %s", svname,
                                            switch_label_c_const(lb)));
            }
            StrBuf arm_decls;
            sb_init(&arm_decls);
            int push_scope = tagged && sc->nbindings > 0;
            if (push_scope) {
                var_scope_push(cg);
                int vidx = (int)sc->vals[0]->as.int_lit.value;
                for (int k = 0; k < sc->nbindings; k++) {
                    const char *bn = sc->bindings[k];
                    if (!strcmp(bn, "_"))
                        continue;
                    const char *bt = ed->v_types[vidx][k];
                    var_redecl_check(cg, bn, sc->line);
                    var_push(cg, bn, bt);
                    sb_append(&arm_decls,
                              xasprintf("%s %s = %s.u.v%d._%d; ",
                                        ctype_of(cg, bt), sanitize_ident(bn),
                                        svname, vidx, k));
                }
            }
            const char *saved = expect_push(cg, t);
            const char *vt = infer_type(cg, sc->value);
            char *v = gen_expr(cg, sc->value);
            cg->expect = saved;
            v = maybe_cast(cg, t, vt, v);
            v = switch_arm_owned(cg, t, v, sc->value);
            move_consume(cg, sc->value);
            if (push_scope)
                var_scope_pop(cg);
            sb_append(&b, xasprintf(") { %s%s = %s; } ", arm_decls.data,
                                    tname, v));
        }
        if (e->as.switch_expr.def) {
            const char *saved = expect_push(cg, t);
            const char *dt = infer_type(cg, e->as.switch_expr.def);
            char *d = gen_expr(cg, e->as.switch_expr.def);
            cg->expect = saved;
            d = maybe_cast(cg, t, dt, d);
            d = switch_arm_owned(cg, t, d, e->as.switch_expr.def);
            move_consume(cg, e->as.switch_expr.def);
            if (e->as.switch_expr.ncases > 0)
                sb_append(&b, "else ");
            sb_append(&b, xasprintf("{ %s = %s; } ", tname, d));
        }
        /* A fresh scrutinee is released once an arm has taken its own
           reference to anything it returns (switch_arm_owned). */
        sb_append(&b, rc_tmp_release(cg, e->as.switch_expr.scrut, st, svname));
        sb_append(&b, xasprintf("%s; })", tname));
        return b.data;
    }
    }
    return NULL; /* unreachable */
}

/* ------------------------------------------------------------------ */
/* Statement code generation                                           */
/* ------------------------------------------------------------------ */

void gen_print_val(CG *cg, const char *t, const char *v, int newline,
                   int line) {
    if (is_int(t) && is_signed_int(t)) {
        emit_line(cg, "printf(\"%%lld%s\", (long long)(%s));",
                  newline ? "\\n" : "", v);
    } else if (is_int(t)) {
        emit_line(cg, "printf(\"%%llu%s\", (unsigned long long)(%s));",
                  newline ? "\\n" : "", v);
    } else if (!strcmp(t, "f32")) {
        emit_line(cg, "sl_print_f32((float)(%s), %d);", v, newline);
    } else if (is_flt(t)) {
        emit_line(cg, "sl_print_f64((double)(%s), %d);", v, newline);
    } else if (!strcmp(t, "bool")) {
        if (newline)
            emit_line(cg, "puts((%s) ? \"true\" : \"false\");", v);
        else
            emit_line(cg, "fputs((%s) ? \"true\" : \"false\", stdout);", v);
    } else if (is_bytes(t)) {
        emit_line(cg, "fwrite((%s)->ptr, 1, (size_t)(%s)->len, stdout);", v,
                  v);
        if (newline)
            emit_line(cg, "putchar(10);");
    } else if (is_wire(t)) {
        emit_line(cg, "fwrite((%s).ptr, 1, (size_t)(%s).len, stdout);", v, v);
        if (newline)
            emit_line(cg, "putchar(10);");
    } else if (is_until(t)) {
        emit_line(cg, "printf(\"%%lld%s\", (long long)(%s));",
                  newline ? "\\n" : "", v);
    } else if (is_fault(t)) {
        emit_line(cg, "sl_fault_print(%s, %d);", v, newline ? 1 : 0);
    } else if (is_peer(t)) {
        emit_line(cg,
                  "({ sl_peer _sl_p = %s; printf(\"%%u.%%u.%%u.%%u:%%u%s\", "
                  "(unsigned)((_sl_p.addr >> 24) & 255u), "
                  "(unsigned)((_sl_p.addr >> 16) & 255u), "
                  "(unsigned)((_sl_p.addr >> 8) & 255u), "
                  "(unsigned)(_sl_p.addr & 255u), "
                  "(unsigned)_sl_p.port); });",
                  v, newline ? "\\n" : "");
    } else if (is_enum(cg, t)) {
        EnumDef *ed = enum_find_canon(cg, t);
        if (ed->has_payload)
            cg_error(line,
                     "cannot print tagged enum %s directly; use inspect() or "
                     "'switch'",
                     ed->name);
        char *m = mangle_enum(t);
        if (newline)
            emit_line(cg, "puts(sl_enum_name((int32_t)(%s), %s_names, "
                          "%s_values, %d));",
                      v, m, m, ed->nvariants);
        else
            emit_line(cg, "fputs(sl_enum_name((int32_t)(%s), %s_names, "
                          "%s_values, %d), stdout);",
                      v, m, m, ed->nvariants);
    } else if (!is_str(t)) {
        cg_error(line,
                 "cannot print a value of type %s directly", t);
    } else { /* str */
        if (newline)
            emit_line(cg, "puts(%s);", v);
        else
            emit_line(cg, "fputs(%s, stdout);", v);
    }
}

void gen_print(CG *cg, Expr *call, int newline) {
    Expr *arg = call->as.call.args[0];
    const char *t = infer_type(cg, arg);
    char *v = gen_expr(cg, arg);
    /* Bound to a temp when it is one (released after printing), and for
       bytes/wire always: their printing names the value twice, which
       pasted the expression -- a call, say -- twice. */
    int tmp = rc_is_tmp(cg, arg, t);
    if (tmp || is_bytes(t) || is_wire(t)) {
        emit_line(cg, "{ %s _sl_pv = %s;", ctype_of(cg, t), v);
        cg->indent++;
        gen_print_val(cg, t, "_sl_pv", newline, call->line);
        if (tmp)
            emit_line(cg, "%s", rc_tmp_release(cg, arg, t, "_sl_pv"));
        cg->indent--;
        emit_line(cg, "}");
        return;
    }
    gen_print_val(cg, t, v, newline, call->line);
}

