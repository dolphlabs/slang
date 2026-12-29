/* Split out of the original monolithic codegen.c -- see
 * internal.h for the shared CG state and cross-file API. */

#include "internal.h"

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
                    return fs->is_extern ? extern_sym(fs)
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
            return fs->is_extern ? extern_sym(fs)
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

/* `a op b`: b runs while a's value is held (hold.c). */
static void hold_operands(CG *cg, Expr *e) {
    hold_expr(cg, e->as.binary.lhs, hold_expr_eff(cg, e->as.binary.rhs));
}

/* Whether `e` is a `+` that makes a str. */
static int is_str_concat(CG *cg, Expr *e) {
    if (e->kind != EX_BINARY || strcmp(e->as.binary.op, "+"))
        return 0;
    const char *lt = infer_type(cg, e->as.binary.lhs);
    const char *rt = infer_type(cg, e->as.binary.rhs);
    return is_str(lt) || is_str(rt) || is_fault(lt) || is_fault(rt) ||
           (is_enum(cg, lt) && !is_tagged_enum(cg, lt)) ||
           (is_enum(cg, rt) && !is_tagged_enum(cg, rt));
}

/* The most operands joined at once: sl_str_join keeps their lengths in an
 * array of this size. */
#define CONCAT_MAX 16

/* The operands of a chain of str `+`, last first: a + b + c, and
 * a + (b + c), are three. A chain with more than `room` keeps its beginning
 * as one operand, a concatenation of its own. */
static int concat_parts(CG *cg, Expr *e, Expr **out, int room) {
    if (room < 2 || e->hold || !is_str_concat(cg, e)) {
        out[0] = e;
        return 1;
    }
    int n = concat_parts(cg, e->as.binary.rhs, out, room - 1);
    return n + concat_parts(cg, e->as.binary.lhs, out + n, room - n);
}

static char *gen_string_concat(CG *cg, Expr *e) {
    Expr *parts[CONCAT_MAX];
    int n = concat_parts(cg, e, parts, CONCAT_MAX);
    for (int i = 0; i < n / 2; i++) {
        Expr *t = parts[i];
        parts[i] = parts[n - 1 - i];
        parts[n - 1 - i] = t;
    }
    /* Nothing is copied until every operand has run, so a str is held while
     * those after it do. Any other operand is made a str at once. */
    int eff = 0;
    for (int i = n - 1; i >= 0; i--) {
        if (is_str(infer_type(cg, parts[i])))
            hold_expr(cg, parts[i], eff);
        eff |= hold_expr_eff(cg, parts[i]);
    }
    /* The operands would otherwise be embedded directly as arguments, whose
     * relative evaluation order C leaves unspecified: sequence them into
     * named temps, left to right, one at a time, so each temp exists before
     * the next operand is generated. */
    const char *sc = ctype_of(cg, "str");
    StrBuf prelude, args, rel;
    sb_init(&prelude);
    sb_init(&args);
    sb_init(&rel);
    int seq_id = cg->tmp_id++;
    for (int i = 0; i < n; i++) {
        const char *t = infer_type(cg, parts[i]);
        char *v = conv_to_str(cg, t, gen_expr(cg, parts[i]));
        v = sequence_one(seq_id, i, sc, v, &prelude);
        sb_append(&args, xasprintf("%s%s", i ? ", " : "", v));
        /* A string literal is a C literal in .rodata, never an RC block:
           releasing it is a runtime no-op, but under -O2 GCC inlines the
           header write and warns (-Wstringop-overflow) about rc at -8. */
        if (strcmp(t, "str") != 0 || (expr_is_rc_fresh(cg, parts[i]) &&
                                      parts[i]->kind != EX_STRING))
            sb_append(&rel, xasprintf("sl_release_str((void *)%s); ", v));
    }
    if (n == 2)
        return xasprintf("({ %sconst char *_sl_sc = sl_str_concat(%s); %s_sl_sc; })",
                         prelude.data, args.data, rel.len ? rel.data : "");
    return xasprintf("({ %sconst char *_sl_sc = sl_str_join("
                     "(const char *const[]){ %s }, %d); %s_sl_sc; })",
                     prelude.data, args.data, n, rel.len ? rel.data : "");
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
        a = sequence_one(seq_id, 0, rc, a,
                         &prelude);
        b = maybe_cast(cg, bcast_t, rt, gen_expr(cg, e->as.binary.rhs));
        b = lit_at_width(cg, e->as.binary.rhs, bcast_t, b);
        b = sequence_one(seq_id, 1, ctype_of(cg, bcast_t), b, &prelude);
    }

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
    hold_operands(cg, e);
    int tmp_l = rc_is_tmp(cg, e->as.binary.lhs, lt);
    int tmp_r = rc_is_tmp(cg, e->as.binary.rhs, rt);
    int flat = expr_is_flat(cg, e->as.binary.lhs) &&
               expr_is_flat(cg, e->as.binary.rhs) && !tmp_l && !tmp_r;
    StrBuf prelude;
    sb_init(&prelude);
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
        a = sequence_one(seq_id, 0, ct, a,
                         &prelude);
        b = gen_expr(cg, e->as.binary.rhs);
        if (widen)
            b = maybe_cast(cg, pt, rt, b);
        b = sequence_one(seq_id, 1, ct, b,
                         &prelude);
    }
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

/* The builtins. push/chan_send/has/del, the 2-argument ones, sequence
 * their arguments the way gen_call does -- generate, cast, sequence, one
 * at a time -- since C leaves the order of a runtime helper's arguments
 * unspecified. */
char *gen_builtin_call(CG *cg, Expr *e, int *handled) {
    const char *name = e->as.call.name;
    *handled = 1;
    move_consume(cg, e);

    if (!strcmp(name, "__pg_rows_as")) return pg_rows_gen(cg, e);

    if (!strcmp(name, "len")) {
        const char *t = infer_type(cg, e->as.call.args[0]);
        char *a = gen_expr(cg, e->as.call.args[0]);
        char *inner;
        long long fixed_n;
        if (is_fixed(t)) {
            fixed_parts(t, &fixed_n);
            inner = xasprintf("((void)(%s), %lldLL)", a, fixed_n);
        } else if (is_str(t))
            inner = xasprintf("((long long)strlen(%s))", a);
        else if (is_map(t))
            inner = xasprintf("((%s)->count)", a);
        else if (is_wire(t))
            inner = xasprintf("((%s).len)", a);
        else
            inner = xasprintf("((%s)->len)", a);
        return with_prelude(NULL, inner);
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
        char *xs = gen_expr(cg, e->as.call.args[0]);
        xs = sequence_one(seq_id, 0, ctype_of(cg, at), xs, &prelude);
        char *v = maybe_cast(cg, elem, vt, gen_expr(cg, e->as.call.args[1]));
        v = sequence_one(seq_id, 1, ctype_of(cg, elem), v, &prelude);
        const char *ec = ctype_of(cg, elem);
        /* An element with no reference in it ([int], [float], a
         * pointer-free struct) is stored inline while the list has room:
         * the store is the whole push, with no call. Only growing calls
         * sl_arr_push. */
        {
            char *ret = rc_store_retain(cg, elem, "_sl_rcp",
                                        expr_is_rc_fresh(cg, e->as.call.args[1]));
            if (ret[0])
                v = xasprintf("({ %s _sl_rcp = %s; %s_sl_rcp; })", ec, v, ret);
        }
        if (elem_trace_flag(cg, elem) == 2) {
            char *slow = with_prelude(NULL,
                xasprintf("sl_arr_push(_sl_a, &_sl_v, sizeof(%s))", ec));
            char *fast = xasprintf(
                "({ %s _sl_v = %s; sl_arr *_sl_a = %s; "
                "if (__builtin_expect(_sl_a->len < _sl_a->cap, 1)) "
                "((%s *)(void *)_sl_a->data)[_sl_a->len++] = _sl_v; "
                "else %s; _sl_a; })",
                ec, v, xs, ec, slow);
            if (prelude.data && prelude.data[0])
                return xasprintf("({ %s%s; })", prelude.data, fast);
            return fast;
        }
        const char *share_push = rc_store_share(cg, elem, "_sl_a", "_sl_v");
        char *inner = xasprintf(
            "({ %s _sl_v = %s; sl_arr *_sl_a = %s; %ssl_arr_push(_sl_a, "
            "&_sl_v, sizeof(%s)); _sl_a; })",
            ec, v, xs, share_push, ec);
        char *result = with_prelude(prelude.data, inner);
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
        return with_prelude(NULL, inner);
    }
    if (!strcmp(name, "to_str")) {
        const char *t = infer_type(cg, e->as.call.args[0]);
        char *a = gen_expr(cg, e->as.call.args[0]);
        char *inner = conv_to_str(cg, t, a);
        /* A call's result carries its own reference (expr_is_rc_fresh);
           to_str of a str is that str, so it takes one. `let b = to_str(a)`
           otherwise released a twice. */
        if (is_str(t) && !expr_is_rc_fresh(cg, e->as.call.args[0]))
            inner = xasprintf("({ const char *_sl_ts = %s; "
                              "sl_retain_str((void *)_sl_ts); _sl_ts; })",
                              inner);
        return with_prelude(NULL, inner);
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
        return with_prelude(NULL, inner);
    }
    if (!strcmp(name, "to_bytes")) {
        char *a = gen_expr(cg, e->as.call.args[0]);
        /* A wire (arena memory, not reference-counted) is copied into bytes in one
           allocation. Without this, stdlib/http copied its receive buffer
           a byte at a time -- `out = out + one_byte` -- on EVERY recv, so
           reading a request was quadratic in its size: a 50KB body took a
           second, a 200KB one about fifteen. */
        if (is_wire(infer_type(cg, e->as.call.args[0]))) {
            int id = cg->tmp_id++;
            char *inner = xasprintf("({ sl_wire _sl_tw%d = %s; "
                                    "sl_bytes_new(_sl_tw%d.ptr, _sl_tw%d.len); })",
                                    id, a, id, id);
            return with_prelude(NULL, inner);
        }
        char *inner = xasprintf("sl_bytes_from_str(%s)", a);
        return with_prelude(NULL, inner);
    }
    if (!strcmp(name, "bytes_ptr")) {
        char *a = gen_expr(cg, e->as.call.args[0]);
        char *inner = xasprintf("((void *)(%s)->ptr)", a);
        return with_prelude(NULL, inner);
    }
    if (!strcmp(name, "wire_put") || !strcmp(name, "wire_put_bytes")) {
        char *w = gen_expr(cg, e->as.call.args[0]);
        char *off = gen_expr(cg, e->as.call.args[1]);
        char *src = gen_expr(cg, e->as.call.args[2]);
        const char *fn = !strcmp(name, "wire_put_bytes")
                             ? "sl_wire_put_bytes"
                             : "sl_wire_put";
        char *inner = xasprintf("%s(%s, %s, %s)", fn, w, off, src);
        return with_prelude(NULL, inner);
    }
    if (!strcmp(name, "make_chan")) {
        /* cg->expect must still hold the annotated chan[T] target,
         * exactly as ctor_infer relies on for some/none/ok/err. The
         * element kind is gen_list's (elem_trace_flag). */
        const char *ct = infer_type(cg, e);
        char *elem = chan_elem(ct);
        char *a = gen_expr(cg, e->as.call.args[0]);
        char *inner = xasprintf("sl_chan_new(sizeof(%s), (int)(%s), %d)",
                                ctype_of(cg, elem), a, elem_trace_flag(cg, elem));
        return with_prelude(NULL, inner);
    }
    if (!strcmp(name, "chan_send")) {
        const char *ct = infer_type(cg, e->as.call.args[0]);
        char *elem = chan_elem(ct);
        StrBuf prelude;
        sb_init(&prelude);
        int seq_id = cg->tmp_id++;
        char *ch = gen_expr(cg, e->as.call.args[0]);
        ch = sequence_one(seq_id, 0, ctype_of(cg, ct), ch, &prelude);
        const char *saved = expect_push(cg, elem);
        const char *vt = infer_type(cg, e->as.call.args[1]);
        char *v = gen_expr(cg, e->as.call.args[1]);
        cg->expect = saved;
        v = maybe_cast(cg, elem, vt, v);
        v = sequence_one(seq_id, 1, ctype_of(cg, elem), v, &prelude);
        int id = cg->tmp_id++;
        char *cv = xasprintf("_sl_cv%d", id);
        const char *rc_send = xasprintf(
            "%s%s", rc_publish(cg, elem, cv),
            rc_store_retain(cg, elem, cv, expr_is_rc_fresh(cg, e->as.call.args[1])));
        char *inner = xasprintf(
            "({ %s _sl_cv%d = %s; %ssl_chan_send(%s, &_sl_cv%d); })",
            ctype_of(cg, elem), id, v, rc_send, ch, id);
        return with_prelude(prelude.data, inner);
    }
    if (!strcmp(name, "chan_recv")) {
        const char *ct = infer_type(cg, e->as.call.args[0]);
        char *elem = chan_elem(ct);
        char *ch = gen_expr(cg, e->as.call.args[0]);
        int id = cg->tmp_id++;
        const char *ec = ctype_of(cg, elem);
        const char *oc = opt_cname(cg, elem);
        /* A checkpoint before the receive, which may block; the opt is a
         * value built from the received slot afterwards. */
        int rid = cg->tmp_id++;
        char *inner = xasprintf(
            "({ %s _sl_cv%d; "
            "sl_rt_checkpoint_s(SL_SELF()); "
            "int _sl_rcvok%d = sl_chan_recv(%s, &_sl_cv%d); "
            "_sl_rcvok%d ? (%s){ .has = true, .v = _sl_cv%d } : (%s){ .has = false }; })",
            ec, id,
            rid, ch, id,
            rid, oc, id, oc);
        return with_prelude(NULL, inner);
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
         * A checkpoint comes first, since the wait may block; the result
         * is a value built after it. */
        char *inner = xasprintf(
            "({ %s _sl_jv%d; "
            "sl_rt_checkpoint_s(SL_SELF()); "
            "sl_join *_sl_jh%d = %s; "
            "int _sl_jok%d = sl_join_wait(_sl_jh%d, &_sl_jv%d); "
            "%s _sl_jr%d = _sl_jok%d ? (%s){ .ok = true, .v = _sl_jv%d } "
            ": (%s){ .ok = false, .e = sl_join_err(_sl_jh%d) }; "
            "_sl_jr%d; })",
            ec, id,
            id, h,
            id, id, id,
            rct, id, id, rct, id, rct, id,
            id);
        return with_prelude(NULL, inner);
    }
    if (!strcmp(name, "chan_close")) {
        char *ch = gen_expr(cg, e->as.call.args[0]);
        char *inner = xasprintf("sl_chan_close(%s)", ch);
        return with_prelude(NULL, inner);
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
         * into .e (releasing a literal is a no-op).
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
        return with_prelude(NULL, inner);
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
        return with_prelude(NULL, inner);
    }
    if (!strcmp(name, "make_mutex")) {
        char *inner = xstrdup("sl_mutex_new()");
        return with_prelude(NULL, inner);
    }
    if (!strcmp(name, "mutex_lock") || !strcmp(name, "mutex_unlock")) {
        char *m = gen_expr(cg, e->as.call.args[0]);
        char *inner = xasprintf("sl_%s(%s)", name, m);
        return with_prelude(NULL, inner);
    }
    if (!strcmp(name, "mutex_trylock")) {
        char *m = gen_expr(cg, e->as.call.args[0]);
        char *inner = xasprintf("(sl_mutex_trylock(%s) != 0)", m);
        return with_prelude(NULL, inner);
    }
    if (!strcmp(name, "to_le") || !strcmp(name, "to_be")) {
        const char *t = infer_type(cg, e->as.call.args[0]);
        char *a = gen_expr(cg, e->as.call.args[0]);
        if (is_signed_int(t))
            a = xasprintf("(unsigned long long)(long long)(%s)", a);
        else
            a = xasprintf("(unsigned long long)(%s)", a);
        char *inner = xasprintf("sl_%s(%s)", name, a);
        return with_prelude(NULL, inner);
    }
    if (!strcmp(name, "from_le") || !strcmp(name, "from_be")) {
        char *a = gen_expr(cg, e->as.call.args[0]);
        char *inner = xasprintf("((long long)sl_%s(%s))", name, a);
        return with_prelude(NULL, inner);
    }
    if (!strcmp(name, "arena_new")) {
        char *a = gen_expr(cg, e->as.call.args[0]);
        char *inner = xasprintf("sl_arena_new(%s)", a);
        return with_prelude(NULL, inner);
    }
    if (!strcmp(name, "until_of")) {
        char *a = gen_expr(cg, e->as.call.args[0]);
        char *inner = xasprintf("sl_until_of(%s)", a);
        return with_prelude(NULL, inner);
    }
    if (!strcmp(name, "until_never")) {
        char *inner = xstrdup("sl_until_never()");
        return with_prelude(NULL, inner);
    }
    if (!strcmp(name, "until_min")) {
        char *a = gen_expr(cg, e->as.call.args[0]);
        char *b = gen_expr(cg, e->as.call.args[1]);
        char *inner = xasprintf("(sl_until_min(%s, %s))", a, b);
        return with_prelude(NULL, inner);
    }
    if (!strcmp(name, "until_hit")) {
        char *a = gen_expr(cg, e->as.call.args[0]);
        char *inner = xasprintf("(sl_until_hit(%s))", a);
        return with_prelude(NULL, inner);
    }
    if (!strcmp(name, "fault_timeout") || !strcmp(name, "fault_reset") ||
        !strcmp(name, "fault_closed") || !strcmp(name, "fault_io") ||
        !strcmp(name, "fault_refused")) {
        char *inner = xasprintf("sl_%s()", name);
        return with_prelude(NULL, inner);
    }
    if (!strcmp(name, "fault_kind")) {
        char *a = gen_expr(cg, e->as.call.args[0]);
        char *inner = xasprintf("((long long)sl_fault_kind(%s))", a);
        return with_prelude(NULL, inner);
    }
    if (!strcmp(name, "fault_code")) {
        char *a = gen_expr(cg, e->as.call.args[0]);
        char *inner = xasprintf("((long long)sl_fault_code(%s))", a);
        return with_prelude(NULL, inner);
    }
    if (!strcmp(name, "fault_op")) {
        char *a = gen_expr(cg, e->as.call.args[0]);
        char *inner = xasprintf("(sl_fault_opof(%s))", a);
        return with_prelude(NULL, inner);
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
        return with_prelude(NULL, inner);
    }
    if (!strcmp(name, "peer_v4")) {
        char *a = gen_expr(cg, e->as.call.args[0]);
        char *b = gen_expr(cg, e->as.call.args[1]);
        char *c = gen_expr(cg, e->as.call.args[2]);
        char *d = gen_expr(cg, e->as.call.args[3]);
        char *port = gen_expr(cg, e->as.call.args[4]);
        char *inner = xasprintf("sl_peer_v4(%s, %s, %s, %s, %s)", a, b, c,
                                d, port);
        return with_prelude(NULL, inner);
    }
    if (!strcmp(name, "peer_port")) {
        char *a = gen_expr(cg, e->as.call.args[0]);
        char *inner = xasprintf("((long long)sl_peer_port(%s))", a);
        return with_prelude(NULL, inner);
    }
    if (!strcmp(name, "trip_new")) {
        char *inner = xstrdup("sl_trip_new()");
        return with_prelude(NULL, inner);
    }
    if (!strcmp(name, "link_listen")) {
        if (e->as.call.nargs == 2) {
            StrBuf prelude;
            sb_init(&prelude);
            int seq_id = cg->tmp_id++;
            char *p = gen_expr(cg, e->as.call.args[0]);
            p = sequence_one(seq_id, 0, ctype_of(cg, "int"), p, &prelude);
            char *r = gen_expr(cg, e->as.call.args[1]);
            r = sequence_one(seq_id, 1, ctype_of(cg, "int"), r, &prelude);
            char *inner = xasprintf("sl_link_listen_reuse(%s, %s)", p, r);
            char *result = with_prelude(prelude.data,
                inner);
            return result;
        }
        char *a = gen_expr(cg, e->as.call.args[0]);
        char *inner = xasprintf("sl_link_listen(%s)", a);
        return with_prelude(NULL, inner);
    }
    if (!strcmp(name, "link_dial")) {
        StrBuf prelude;
        sb_init(&prelude);
        int seq_id = cg->tmp_id++;
        char *h = gen_expr(cg, e->as.call.args[0]);
        h = sequence_one(seq_id, 0, ctype_of(cg, "str"), h, &prelude);
        char *p = gen_expr(cg, e->as.call.args[1]);
        p = sequence_one(seq_id, 1, ctype_of(cg, "int"), p, &prelude);
        char *u = gen_expr(cg, e->as.call.args[2]);
        u = sequence_one(seq_id, 2, ctype_of(cg, "until"), u, &prelude);
        char *inner = xasprintf("sl_link_dial(%s, %s, %s)", h, p, u);
        char *result = with_prelude(prelude.data, inner);
        return result;
    }
    if (!strcmp(name, "panic")) {
        char *m = gen_expr(cg, e->as.call.args[0]);
        const char *fn = rc_is_tmp(cg, e->as.call.args[0], "str") ? "sl_rt_panic_tmp"
                                                                  : "sl_rt_panic";
        char *inner = xasprintf("%s(%s, %s)", fn, m, panic_at(cg, e->line));
        return with_prelude(NULL, inner);
    }
    if (!strcmp(name, "assert")) {
        /* The message is built only when the assertion FAILS: a ternary,
           not a call with both arguments evaluated up front, so
           assert(ok, "got " + to_str(x)) costs a string concatenation per
           failure rather than per check. */
        char *c = gen_expr(cg, e->as.call.args[0]);
        char *m = e->as.call.nargs == 2 ? gen_expr(cg, e->as.call.args[1])
                                        : xstrdup("\"assertion failed\"");
        const char *fn = e->as.call.nargs == 2 &&
                                 rc_is_tmp(cg, e->as.call.args[1], "str")
                             ? "sl_rt_panic_tmp" : "sl_rt_panic";
        char *inner = xasprintf("((%s) ? (void)0 : %s(%s, %s))", c, fn, m,
                                panic_at(cg, e->line));
        return with_prelude(NULL, inner);
    }
    if (!strcmp(name, "exit")) {
        char *a = gen_expr(cg, e->as.call.args[0]);
        char *inner = xasprintf("exit((int)(%s))", a);
        return with_prelude(NULL, inner);
    }
    if (!strcmp(name, "has") || !strcmp(name, "del")) {
        const char *t = infer_type(cg, e->as.call.args[0]);
        char *k, *v;
        map_kv(t, &k, &v);
        const char *kc = ctype_of(cg, k);
        StrBuf prelude;
        sb_init(&prelude);
        int seq_id = cg->tmp_id++;
        char *m = gen_expr(cg, e->as.call.args[0]);
        m = sequence_one(seq_id, 0, ctype_of(cg, t), m, &prelude);
        const char *ikt = infer_type(cg, e->as.call.args[1]);
        char *ix = maybe_cast(cg, k, ikt, gen_expr(cg, e->as.call.args[1]));
        ix = sequence_one(seq_id, 1, kc, ix,
                          &prelude);
        char *inner;
        if (!strcmp(name, "has"))
            inner = xasprintf("({ %s _sl_k = %s; sl_map_has(%s, &_sl_k); })",
                              kc, ix, m);
        else
            inner = xasprintf("({ %s _sl_k = %s; sl_map_del(%s, &_sl_k); })",
                              kc, ix, m);
        return with_prelude(prelude.data, inner);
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
    if (type_is_rc_managed(cg, target) && !expr_is_rc_fresh(cg, arg)) {
        v = xasprintf("({ %s _sl_rcw = %s; %s((void *)_sl_rcw); _sl_rcw; })",
                      ctype_of(cg, target), v, rc_retain_fn(target));
    } else if (type_is_rc_value(cg, target) && !expr_is_rc_fresh(cg, arg)) {
        v = xasprintf("({ %s _sl_rcw = %s; %s_sl_rcw; })",
                      ctype_of(cg, target), v, rc_val_op_str(cg, "_sl_rcw", target, 3));
    }
    move_consume(cg, arg);
    const char *cn = ctype_of(cg, ty);
    /* An opt and a result are values: building one allocates nothing.
     * Designated initializers zero the side not set, which a drop of the
     * value relies on. */
    if (!strcmp(name, "some"))
        return xasprintf("((%s){ .has = true, .v = %s })", cn, v);
    if (!strcmp(name, "ok"))
        return xasprintf("((%s){ .ok = true, .v = %s })", cn, v);
    return xasprintf("((%s){ .ok = false, .e = %s })", cn, v);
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
    if (!strcmp(name, "chan_send"))
        return i == 0; /* the value sent goes with the message */
    for (int k = 0; all[k]; k++)
        if (!strcmp(name, all[k]))
            return 1;
    if (!strcmp(name, "to_str"))
        return !at || !is_str(at); /* NULL: asked by name only */
    /* assert's message is built only when the assert fails: hoisting it
       would build it every time (and err_of(r) in one panics on ok). */
    return 0;
}

/* What the callee may do to a value its caller still reads. A plain extern
 * call keeps its worker, and C stores nothing into slang objects. During a
 * blocking one the task parks, and any other task may. */
static int call_eff(CG *cg, FuncSig *sig, Expr *e) {
    return sig->is_extern && !sig->is_blocking ? 0 : hold_callee_eff(cg, e);
}

/* f(bytes_ptr(mk()), n) to an extern fn: the pointer is all the argument
 * keeps, so the bytes mk() made are held in a temporary until the call
 * returns, then released. They used to leak. NULL when `arg` is not that;
 * otherwise the caller clears the returned node's c_tmp once `arg` is
 * generated. */
static Expr *hold_bytes_ptr(CG *cg, FuncSig *sig, Expr *arg, StrBuf *pre,
                            StrBuf *post, int *uw_first) {
    if (!sig->is_extern || arg->kind != EX_CALL || !arg->as.call.name ||
        strcmp(arg->as.call.name, "bytes_ptr") || arg->as.call.nargs != 1)
        return NULL;
    Expr *b = arg->as.call.args[0];
    if (!rc_is_tmp(cg, b, "bytes"))
        return NULL;
    char *tn = sequence_one(cg->tmp_id++, 0, ctype_of(cg, "bytes"),
                            gen_expr(cg, b), pre);
    sb_append(post, rc_tmp_release(cg, b, "bytes", tn));
    uw_tmp_track(cg, pre, uw_first, b, "bytes", tn);
    b->c_tmp = tn;
    return b;
}

/* What runs after each argument of a call is read, the callee (`tail`)
 * included: effs[i] for argument i, effs[nargs] for the receiver. The
 * arguments passed by value are marked for it. */
static int *hold_args(CG *cg, Expr **args, int nargs, FuncSig *sig, int argi,
                      int tail) {
    int *effs = (int *)xmalloc(sizeof(int) * (size_t)(nargs + 1));
    /* a callee given a &mut may store through it */
    int eff = tail | hold_exprs_eff(cg, args, nargs);
    if (!(tail & 1))
        eff = 0;
    for (int i = nargs - 1; i >= 0; i--) {
        const char *pt = sig->param_slang[argi + i];
        effs[i] = eff;
        if (strncmp(pt, "own ", 4) &&
            (type_is_rc_managed(cg, pt) || type_is_rc_value(cg, pt)))
            hold_expr(cg, args[i], eff);
        eff |= hold_expr_eff(cg, args[i]);
    }
    effs[nargs] = eff;
    return effs;
}

/* An argument passed by reference: `&h.v`, or an object where a `&` to it
 * is taken. Holds what it points into (hold_owner, hold_value). */
static Expr *hold_borrow(CG *cg, Expr *arg, const char *pt, int eff,
                         StrBuf *pre, StrBuf *post, int *uw_first) {
    char *in;
    TypeWrap w = type_wrap(pt, &in);
    if (w != TW_REF && w != TW_REFMUT)
        return NULL;
    if (arg->kind == EX_UNARY && arg->as.unary.op[0] == '&') {
        Expr *lent =
            hold_lent(cg, arg->as.unary.operand, pt, eff, pre, post, uw_first);
        return lent ? lent
                    : hold_owner(cg, arg->as.unary.operand, eff, pre, post,
                                 uw_first);
    }
    return hold_value(cg, arg, eff, pre, post, uw_first);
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
        for (int i = 0; i < nargs; i++) {
            const char *pt = ed->v_types[v][i];
            const char *saved = expect_push(cg, pt);
            const char *at = infer_type(cg, e->as.call.args[i]);
            char *a = gen_expr(cg, e->as.call.args[i]);
            cg->expect = saved;
            char *casted = maybe_cast(cg, pt, at, a);
            if (type_is_rc_managed(cg, pt) && !expr_is_rc_fresh(cg, e->as.call.args[i])) {
                casted = xasprintf("({ %s _sl_rcw = %s; %s((void *)_sl_rcw); _sl_rcw; })",
                                   ctype_of(cg, pt), casted, rc_retain_fn(pt));
            } else if (type_is_rc_value(cg, pt) && !expr_is_rc_fresh(cg, e->as.call.args[i])) {
                casted = xasprintf("({ %s _sl_rcw = %s; %s_sl_rcw; })",
                                   ctype_of(cg, pt), casted, rc_val_op_str(cg, "_sl_rcw", pt, 3));
            }
            names[i] = sequence_one(seq_id, i, ctype_of(cg, pt),
                                    casted, &prelude);
            move_consume(cg, e->as.call.args[i]);
        }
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
        /* the map or channel, while the key or value is computed */
        if (e->as.call.nargs == 2 &&
            (!strcmp(name, "has") || !strcmp(name, "del") ||
             !strcmp(name, "chan_send")))
            hold_expr(cg, e->as.call.args[0],
                      hold_expr_eff(cg, e->as.call.args[1]));
        /* A builtin that only reads an argument leaves a temporary one
           (len(f()), to_int(a + b)) to be released after it: bound to a
           C temp first, which the builtin's own code then names. */
        StrBuf pre, post;
        sb_init(&pre);
        sb_init(&post);
        int ntmp = 0;
        int uw_first = -1;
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
            uw_tmp_track(cg, &pre, &uw_first, a, at, tn);
            a->c_tmp = tn;
            ntmp++;
        }
        char *r = gen_builtin_call(cg, e, &handled);
        if (uw_first >= 0)
            sb_append(&post, uw_tmp_close(cg, uw_first));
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
        if (handled) {
            note_native(cg, NULL, name, e->line);
            return r;
        }
    }

    FuncSig *sig = NULL;
    char *selfexpr = NULL;
    const char *recv_name = NULL; /* the variable selfexpr is */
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
            if (!strcmp(pkg, "c") && is_native_pkg(cg, pkg))
                return c_call_gen(cg, right, e);
            sig = sig_find_in(cg, pkg, right);
            if (!sig && is_native_pkg(cg, pkg)) {
                note_native(cg, pkg, right, e->line);
                return native_gen(cg, pkg, right, e);
            }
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
                    return with_prelude(NULL,
                                          inner);
                }
                if (!strcmp(right, "alloc_bytes")) {
                    char *n = gen_expr(cg, e->as.call.args[0]);
                    char *inner = xasprintf(
                        "((uint8_t *)sl_arena_alloc(%s, (size_t)(%s), 1))",
                        self, n);
                    return with_prelude(NULL, inner);
                }
                if (!strcmp(right, "reset")) {
                    char *inner = xasprintf("sl_arena_reset(%s)", self);
                    return with_prelude(NULL, inner);
                }
                if (!strcmp(right, "left")) {
                    char *inner = xasprintf("sl_arena_left(%s)", self);
                    return with_prelude(NULL, inner);
                }
                if (!strcmp(right, "wire")) {
                    char *n = gen_expr(cg, e->as.call.args[0]);
                    char *inner = xasprintf(
                        "({ long long _sl_n = %s; sl_wire_make((unsigned "
                        "char *)sl_arena_alloc(%s, (size_t)_sl_n, 1), "
                        "_sl_n); })",
                        n, self);
                    return with_prelude(NULL,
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
                    return with_prelude(NULL, inner);
                }
                if (!strcmp(right, "down")) {
                    char *inner = xasprintf("(sl_trip_down(%s))", self);
                    return with_prelude(NULL,
                                          inner);
                }
                cg_error(e->line, "type 'trip' has no method '%s'", right);
            }
            if (type_is_link(recv_t)) {
                char *self = gen_ident_name(cg, left, e->line);
                char *innerw;
                if (type_wrap(recv_t, &innerw) == TW_NONE)
                    self = xasprintf("(&(%s))", self);
                if (!strcmp(right, "accept") || !strcmp(right, "recv") ||
                    !strncmp(right, "send", 4) || !strcmp(right, "tls_accept"))
                    note_wait(cg, xasprintf("calls link.%s", right), e->line);
                if (!strcmp(right, "accept")) {
                    char *u = gen_expr(cg, e->as.call.args[0]);
                    char *inner = xasprintf("sl_link_accept(%s, %s)", self,
                                            u);
                    return with_prelude(NULL, inner);
                }
                if (!strcmp(right, "send") || !strcmp(right, "recv") ||
                    !strcmp(right, "send_bytes") ||
                    !strcmp(right, "send_static")) {
                    hold_exprs(cg, e->as.call.args, e->as.call.nargs, 0);
                    StrBuf prelude;
                    sb_init(&prelude);
                    int seq_id = cg->tmp_id++;
                    const char *wt =
                        infer_type(cg, e->as.call.args[0]);
                    char *w = gen_expr(cg, e->as.call.args[0]);
                    char *u = NULL;
                    const char *op = right;
                    if (!strcmp(right, "send_bytes")) {
                        char *b = w;
                        b = sequence_one(seq_id, 0,
                                         ctype_of(cg, "bytes"), b, &prelude);
                        u = gen_expr(cg, e->as.call.args[1]);
                        u = sequence_one(seq_id, 1,
                                         ctype_of(cg, "until"), u, &prelude);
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
                        char *result = with_prelude(prelude.data, inner);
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
                        u2 = sequence_one(seq_id, 0,
                                          ctype_of(cg, "until"), u2, &prelude);
                        char *inner = xasprintf(
                            "sl_link_send_static(%s, sl_bytes_static((const unsigned char *)%s, %lld), %s)",
                            self,
                            c_bytes_literal(lit->as.bytes_lit.data,
                                            lit->as.bytes_lit.len),
                            lit->as.bytes_lit.len, u2);
                        char *result = with_prelude(prelude.data, inner);
                        (void)wt;
                        (void)w;
                        return result;
                    }
                    w = sequence_one(seq_id, 0, ctype_of(cg, "wire"), w,
                                     &prelude);
                    u = gen_expr(cg, e->as.call.args[1]);
                    u = sequence_one(seq_id, 1, ctype_of(cg, "until"), u,
                                     &prelude);
                    (void)wt;
                    (void)op;
                    char *inner = xasprintf("sl_link_%s(%s, %s, %s)", right,
                                            self, w, u);
                    char *result = with_prelude(prelude.data, inner);
                    return result;
                }
                if (!strcmp(right, "split")) {
                    char *inner = xasprintf("sl_link_split(%s)", self);
                    return with_prelude(NULL, inner);
                }
                if (!strcmp(right, "tls_accept")) {
                    StrBuf prelude;
                    sb_init(&prelude);
                    int seq_id = cg->tmp_id++;
                    char *ctx = gen_expr(cg, e->as.call.args[0]);
                    ctx = sequence_one(seq_id, 0, ctype_of(cg, "rawptr"), ctx,
                                       &prelude);
                    char *u = gen_expr(cg, e->as.call.args[1]);
                    u = sequence_one(seq_id, 1, ctype_of(cg, "until"), u,
                                     &prelude);
                    char *inner = xasprintf("sl_link_tls_accept(%s, %s, %s)",
                                            self, ctx, u);
                    char *result = with_prelude(prelude.data, inner);
                    return result;
                }
                if (!strcmp(right, "peer")) {
                    char *inner = xasprintf("sl_link_peer(%s)", self);
                    return with_prelude(NULL,
                                          inner);
                }
                if (!strcmp(right, "port")) {
                    char *inner = xasprintf("sl_link_port(%s)", self);
                    return with_prelude(NULL,
                                          inner);
                }
                if (!strcmp(right, "peer_certs")) {
                    char *inner = xasprintf("sl_link_peer_certs(%s)", self);
                    return with_prelude(NULL,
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
            recv_name = left;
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
    note_call(cg, sig, callee != NULL, e->line);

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
        /* a fn value is a plain C function pointer: this only fixes the
         * order */
        callee = sequence_one(cg->tmp_id++, 0,
                              ctype_of(cg, callee_expr_t),
                              callee, &prelude);
    }
    int has_rc_tmp = 0;
    int self_uw = -1;
    int *effs = hold_args(cg, e->as.call.args, nargs, sig, argi,
                          call_eff(cg, sig, e));
    if (selfexpr) {
        Expr recv;
        memset(&recv, 0, sizeof recv);
        recv.kind = EX_IDENT;
        recv.line = e->line;
        recv.as.ident.name = (char *)recv_name;
        char *in;
        if (type_wrap(sig->param_slang[0], &in) == TW_NONE &&
            hold_value(cg, &recv, effs[nargs], &prelude, &rc_epilogue,
                       &self_uw))
            selfexpr = xstrdup(recv.c_tmp);
    }
    {
        for (int i = 0; i < nargs; i++) {
            Expr *arg = e->as.call.args[i];
            const char *pt = sig->param_slang[argi + i];
            char *tw_in = NULL;
            TypeWrap tw = type_wrap(pt, &tw_in);
            free(tw_in);
            if (arg->kind != EX_STRING && expr_is_rc_fresh(cg, arg) &&
                tw != TW_OWN &&
                (type_is_rc_managed(cg, pt) || type_is_rc_value(cg, pt))) {
                has_rc_tmp = 1;
                break;
            }
        }
    }
    int seq_id = (nargs > 1 || has_rc_tmp) ? cg->tmp_id++ : -1;
    int uw_first = self_uw;
    for (int i = 0; i < nargs; i++) {
        const char *pt = sig->param_slang[argi + i];
        Expr *held = hold_borrow(cg, e->as.call.args[i], pt, effs[i], &prelude,
                                 &rc_epilogue, &uw_first);
        const char *saved = expect_push(cg, pt);
        const char *at = infer_type(cg, e->as.call.args[i]);
        Expr *buf = hold_bytes_ptr(cg, sig, e->as.call.args[i], &prelude,
                                   &rc_epilogue, &uw_first);
        char *a = gen_expr(cg, e->as.call.args[i]);
        note_callback_arg(cg, sig, e->as.call.args[i]);
        if (held)
            held->c_tmp = NULL;
        if (buf)
            buf->c_tmp = NULL;
        cg->expect = saved;
        char *casted = maybe_cast(cg, pt, at, a);
        const char *ctype = ctype_of(cg, pt);
        names[i] = sequence_one(seq_id, i, ctype,
                                casted, &prelude);
        if (e->as.call.args[i]->kind != EX_STRING &&
            expr_is_rc_fresh(cg, e->as.call.args[i])) {
            char *tw_in = NULL;
            TypeWrap tw = type_wrap(pt, &tw_in);
            free(tw_in);
            if (tw != TW_OWN) {
                if (type_is_rc_managed(cg, pt))
                    sb_append(&rc_epilogue, xasprintf("%s((void *)%s); ",
                                                      rc_release_fn(pt), names[i]));
                else if (type_is_rc_value(cg, pt))
                    sb_append(&rc_epilogue, rc_val_op_str(cg, names[i], pt, 0));
                /* held until the call returns: a panic in it drops it */
                if (names[i][0] == '_') {
                    int k = uw_tmp_open(cg, &prelude, names[i], pt);
                    if (k >= 0 && uw_first < 0)
                        uw_first = k;
                }
            }
        }
    }
    if (uw_first >= 0)
        sb_append(&rc_epilogue, uw_tmp_close(cg, uw_first));
    StrBuf sb;
    sb_init(&sb);
    char *mangled = callee ? callee
                           : sig->is_extern ? extern_sym(sig)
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

    /* The argument-sequencing prelude goes ahead of the call. */
    return with_prelude(prelude.data, sb.data);
}

/* A switch expression's value is fresh (expr_is_rc_fresh): an arm that is
 * not -- a payload binding, a local -- takes a reference here. Before, a
 * fresh arm (case 1 { mk() }) leaked, and the scrutinee could not be
 * released under an arm returning a piece of it. */
static char *switch_arm_owned(CG *cg, const char *t, char *v, Expr *arm) {
    if (expr_is_rc_fresh(cg, arm))
        return v;
    char *ret = rc_store_retain(cg, t, "_sl_ra", 0);
    if (!ret[0] || (!type_is_rc_managed(cg, t) && !type_is_rc_value(cg, t)))
        return v;
    return xasprintf("({ %s _sl_ra = %s; %s_sl_ra; })", ctype_of(cg, t), v, ret);
}

/* recv.name(args) where recv is an arbitrary expression (EX_METHOD).
 *
 * gen_call may assume a method receiver is a plain identifier, with no
 * ordering hazard. None of that holds here: the receiver can be a call,
 * and it must run exactly once, before the arguments. So it is sequenced
 * FIRST, always (even with no arguments, unlike gen_call's `nargs > 1`
 * rule), into a temp. Slot 0 is the receiver; argument i is slot i + 1. */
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
    StrBuf prelude;
    sb_init(&prelude);
    int uw_first = -1;

    char *selfexpr = NULL;
    char *callee = NULL;
    /* A temporary receiver or argument (mk(1).total(mk(2))) is only
       borrowed by the method, like a plain call's (gen_call): released
       once it returns. Leaked before: 84000 blocks in method_recv_gc. */
    StrBuf rc_epilogue;
    sb_init(&rc_epilogue);
    note_call(cg, sig, callee != NULL, e->line);
    int *effs = hold_args(cg, e->as.method.args, nargs, sig, argi,
                          call_eff(cg, sig, e));
    Expr *rheld = NULL;
    if (fld < 0) {
        char *in;
        TypeWrap w = type_wrap(sig->param_slang[0], &in);
        if ((w == TW_REF || w == TW_REFMUT) && expr_lvalue_for_borrow(recv)) {
            rheld = hold_lent(cg, recv, sig->param_slang[0], effs[nargs],
                              &prelude, &rc_epilogue, &uw_first);
            if (!rheld)
                rheld = hold_owner(cg, recv, effs[nargs], &prelude,
                                   &rc_epilogue, &uw_first);
        }
        else if (w != TW_OWN)
            hold_expr(cg, recv, effs[nargs]);
    }
    if (fld >= 0) {
        char *rtmp = sequence_one(seq_id, 0, ctype_of(cg, recv_t),
                                  gen_expr(cg, recv), &prelude);
        callee = xasprintf("((%s)%s%s)", rtmp, struct_access(cg, recv_t),
                           sanitize_ident(name));
        sb_append(&rc_epilogue, rc_tmp_release(cg, recv, recv_t, rtmp));
        uw_tmp_track(cg, &prelude, &uw_first, recv, recv_t, rtmp);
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
                selfexpr = sequence_one(seq_id, 0,
                                        ctype_of(cg, sig->param_slang[0]),
                                        gen_expr(cg, &un), &prelude);
            } else {
                if (sw == TW_REFMUT && rw == TW_NONE) {
                    Expr *cur = recv;
                    while (cur && cur->kind == EX_FIELD)
                        cur = cur->as.field.base;
                    if (cur && cur->kind == EX_INDEX)
                        index_borrow_refused(cg, cur, 1, e->line);
                }
                char *rtmp = sequence_one(seq_id, 0, ctype_of(cg, recv_t), gen_expr(cg, recv),
                                          &prelude);
                sb_append(&rc_epilogue, rc_tmp_release(cg, recv, recv_t, rtmp));
                uw_tmp_track(cg, &prelude, &uw_first, recv, recv_t, rtmp);
                if (rw == TW_NONE)
                    selfexpr = xasprintf("(&(%s))", rtmp);
                else
                    selfexpr =
                        maybe_cast(cg, sig->param_slang[0], recv_t, rtmp);
            }
        } else {
            char *rtmp = sequence_one(seq_id, 0, ctype_of(cg, recv_t), gen_expr(cg, recv),
                                      &prelude);
            selfexpr = maybe_cast(cg, sig->param_slang[0], recv_t, rtmp);
            sb_append(&rc_epilogue, rc_tmp_release(cg, recv, recv_t, rtmp));
            uw_tmp_track(cg, &prelude, &uw_first, recv, recv_t, rtmp);
        }
        free(si);
        free(ri);
    }
    if (rheld)
        rheld->c_tmp = NULL;

    char **names =
        (char **)xmalloc(sizeof(char *) * (size_t)(nargs > 0 ? nargs : 1));
    for (int i = 0; i < nargs; i++) {
        const char *pt = sig->param_slang[argi + i];
        Expr *held = hold_borrow(cg, e->as.method.args[i], pt, effs[i],
                                 &prelude, &rc_epilogue, &uw_first);
        const char *saved = expect_push(cg, pt);
        const char *at = infer_type(cg, e->as.method.args[i]);
        Expr *buf = hold_bytes_ptr(cg, sig, e->as.method.args[i], &prelude,
                                   &rc_epilogue, &uw_first);
        char *a = gen_expr(cg, e->as.method.args[i]);
        if (held)
            held->c_tmp = NULL;
        if (buf)
            buf->c_tmp = NULL;
        cg->expect = saved;
        names[i] = sequence_one(seq_id, i + 1, ctype_of(cg, pt),
                                maybe_cast(cg, pt, at, a), &prelude);
        char *tw_in = NULL;
        TypeWrap tw = type_wrap(pt, &tw_in);
        free(tw_in);
        if (tw != TW_OWN)
        {
            sb_append(&rc_epilogue,
                      rc_tmp_release(cg, e->as.method.args[i], pt, names[i]));
            uw_tmp_track(cg, &prelude, &uw_first, e->as.method.args[i], pt,
                         names[i]);
        }
    }
    if (uw_first >= 0)
        sb_append(&rc_epilogue, uw_tmp_close(cg, uw_first));

    StrBuf sb;
    sb_init(&sb);
    sb_append(&sb, callee ? callee
                          : sig->is_extern ? extern_sym(sig)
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

    char *result = with_prelude(prelude.data, sb.data);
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
                             /* element kinds, as gen_list's */
                             elem_trace_flag(cg, kt), elem_trace_flag(cg, vt)));
    /* Each key/value is sequenced into its own temp, declared directly
     * in this outer ({ ... }) scope, always (not just when there is more
     * than one: sl_map_put needs an addressable &name). */
    int seq_id = cg->tmp_id++;
    for (int i = 0; i < e->as.maplit.npairs; i++)
        hold_expr(cg, e->as.maplit.keys[i],
                  hold_expr_eff(cg, e->as.maplit.vals[i]));
    for (int i = 0; i < e->as.maplit.npairs; i++) {
        cg->expect = ek;
        const char *kit = infer_type(cg, e->as.maplit.keys[i]);
        char *k = maybe_cast(cg, kt, kit, gen_expr(cg, e->as.maplit.keys[i]));
        char *kname = sequence_one(seq_id, i * 2, kc, k, &sb);
        cg->expect = ev;
        const char *vit = infer_type(cg, e->as.maplit.vals[i]);
        char *v = maybe_cast(cg, vt, vit, gen_expr(cg, e->as.maplit.vals[i]));
        char *vname = sequence_one(seq_id, i * 2 + 1, vc, v, &sb);
        if (type_is_rc_managed(cg, kt) &&
            !expr_is_rc_fresh(cg, e->as.maplit.keys[i])) {
            sb_append(&sb, xasprintf("%s((void *)%s); ", rc_retain_fn(kt), kname));
        }
        if (type_is_rc_managed(cg, vt) &&
            !expr_is_rc_fresh(cg, e->as.maplit.vals[i])) {
            sb_append(&sb, xasprintf("%s((void *)%s); ", rc_retain_fn(vt), vname));
        } else if (type_is_rc_value(cg, vt) &&
                   !expr_is_rc_fresh(cg, e->as.maplit.vals[i])) {
            sb_append(&sb, rc_val_op_str(cg, vname, vt, 3));
        }
        sb_append(&sb,
                  xasprintf("sl_map_put(_sl_m, &%s, &%s); ", kname, vname));
    }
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
     * the stores: a field whose evaluation panics leaves no half-built
     * struct behind. */
    StrBuf sb;
    sb_init(&sb);
    StrBuf stores;
    sb_init(&stores);
    sb_append(&sb, "({ ");
    int seq_id = cg->tmp_id++;
    hold_exprs(cg, e->as.structlit.vals, e->as.structlit.nfields, 0);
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
        char *vname = sequence_one(seq_id, j, fc, v, &sb);
        if (type_is_rc_managed(cg, sd->ftypes[fi]) &&
            !expr_is_rc_fresh(cg, e->as.structlit.vals[j])) {
            sb_append(&stores, xasprintf("%s((void *)%s); ", rc_retain_fn(sd->ftypes[fi]), vname));
        } else if (type_is_rc_value(cg, sd->ftypes[fi]) &&
                   !expr_is_rc_fresh(cg, e->as.structlit.vals[j])) {
            sb_append(&stores, rc_val_op_str(cg, vname, sd->ftypes[fi], 3));
        }
        sb_append(&stores,
                  xasprintf("_sl_s%s%s = %s; ",
                            dot, sanitize_ident(sd->fields[fi]), vname));
    }
    if (is_gc) {
        if (arena_here) {
            sb_append(&sb,
                      xasprintf("%s *_sl_s = (%s *)sl_t2_arena_alloc(sl_task_arena(), sizeof(%s), %d); ",
                                sc, sc, sc, sd->type_id));
        } else {
            unsigned rc_flags = struct_hdr_flags(sd);
            sb_append(&sb,
                      xasprintf("%s *_sl_s = (%s *)sl_rc_alloc(sizeof(%s), %d, %u); ",
                                sc, sc, sc, sd->type_id, rc_flags));
        }
    } else {
        /* A value struct holding references has named padding
         * (emit_value_body, program.c) that the stores below never write:
         * zeroed here, or it carries stale stack bytes, and a map hashes
         * and compares a non-string key byte for byte (sl_map_find). */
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

/* C for the place `e` names, something C can assign to or take the address
 * of, when it lies inside a fixed array. Index values go to *prelude, each
 * checked against its array's length; the rest is read where the result is
 * used. An element of a list or a value a call returned is a copy, with no
 * place to store into. */
char *gen_place(CG *cg, Expr *e, StrBuf *prelude) {
    if (e->c_tmp || e->kind == EX_IDENT)
        return gen_expr(cg, e);
    if (e->kind == EX_UNARY && !strcmp(e->as.unary.op, "*") &&
        e->as.unary.operand->kind == EX_IDENT)
        return gen_expr(cg, e);
    if (e->kind == EX_FIELD) {
        infer_type(cg, e); /* the field exists */
        Expr *b = e->as.field.base;
        return xasprintf("%s%s%s", gen_place(cg, b, prelude),
                         struct_access(cg, infer_type(cg, b)),
                         sanitize_ident(e->as.field.name));
    }
    if (e->kind == EX_INDEX && is_fixed(infer_type(cg, e->as.index.base))) {
        long long n;
        fixed_parts(infer_type(cg, e->as.index.base), &n);
        infer_type(cg, e); /* the index is an integer */
        char *base = gen_place(cg, e->as.index.base, prelude);
        int id = cg->tmp_id++;
        sb_append(prelude,
                  xasprintf("long long _sl_fi%d = (long long)(%s); "
                            "if (_sl_fi%d < 0 || _sl_fi%d >= %lldLL) "
                            "sl_rt_error_at(\"array index out of bounds\", "
                            "_sl_fi%d, %lldLL, %s); ",
                            id, gen_expr(cg, e->as.index.index), id, id, n, id,
                            n, panic_at(cg, e->line)));
        return xasprintf("%s.a[_sl_fi%d]", base, id);
    }
    cg_error(e->line, "cannot store into a fixed array here: this reaches it "
                      "through a copy; put the struct in a variable, change "
                      "that, and store it back");
    return NULL;
}

/* A read of a fixed array's element. The array is copied out first only
 * when it is not a place. */
static char *gen_fixed_index(CG *cg, Expr *e) {
    StrBuf pre;
    sb_init(&pre);
    Expr *root = e->as.index.base;
    while (root->kind == EX_FIELD ||
           (root->kind == EX_INDEX &&
            is_fixed(infer_type(cg, root->as.index.base))))
        root = root->kind == EX_FIELD ? root->as.field.base
                                      : root->as.index.base;
    int place = root->c_tmp || root->kind == EX_IDENT ||
                (root->kind == EX_UNARY && !strcmp(root->as.unary.op, "*") &&
                 root->as.unary.operand->kind == EX_IDENT);
    char *held = NULL;
    Expr *b = e->as.index.base;
    if (!place) {
        held = xasprintf("_sl_fb%d", cg->tmp_id++);
        sb_append(&pre, xasprintf("%s %s = %s; ",
                                  ctype_of(cg, infer_type(cg, b)), held,
                                  gen_expr(cg, b)));
        b->c_tmp = held;
    }
    char *el = gen_place(cg, e, &pre);
    if (held)
        b->c_tmp = NULL;
    return xasprintf("({ %s%s; })", pre.data, el);
}

char *gen_index(CG *cg, Expr *e) {
    const char *bt = infer_type(cg, e->as.index.base);
    if (is_fixed(bt))
        return gen_fixed_index(cg, e);
    /* base and index would otherwise be embedded directly as sibling
     * call arguments, whose relative evaluation order C leaves
     * unspecified -- sequence them, base first (see sequence_one).
     * Applies uniformly to all 3 cases below, map included. */
    const char *bc = ctype_of(cg, bt);
    StrBuf prelude;
    sb_init(&prelude);
    int seq_id = cg->tmp_id++;
    char *b = gen_expr(cg, e->as.index.base);
    b = sequence_one(seq_id, 0, bc, b, &prelude);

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
        ix = sequence_one(seq_id, 1, kc, ix,
                          &prelude);
        int id = cg->tmp_id++;
        char *at = panic_at(cg, e->line);
        char *miss = map_miss_call(cg, k, xasprintf("_sl_k%d", id), at);
        /* A temporary key (m["p" + to_str(i)]) is only looked up. */
        char *krel = rc_tmp_release(cg, e->as.index.index, k,
                                    xasprintf("_sl_k%d", id));
        if (krel[0]) {
            /* a missing key panics while the temporary key is held */
            int uw_first = -1;
            uw_tmp_track(cg, &prelude, &uw_first, e->as.index.index, k, ix);
            if (uw_first >= 0)
                krel = xasprintf("%s%s", krel, uw_tmp_close(cg, uw_first));
        }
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
    i = sequence_one(seq_id, 1, map_type("int"), i, &prelude);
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
 * alias can move the storage under the borrow, freeing the old storage
 * while the reference lives. So the borrow is refused with the way out, instead of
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
    int id = cg->tmp_id++;
    char *base_name = xasprintf("_sl_b%d", id);
    sb_append(&prelude,
              xasprintf("%s %s = %s; ", bc, base_name,
                        gen_expr(cg, e->as.slice.base)));

    char *start = e->as.slice.start ? gen_expr(cg, e->as.slice.start)
                                    : xstrdup("0");
    char *end = e->as.slice.end
                    ? gen_expr(cg, e->as.slice.end)
                    : is_wire(bt) ? xasprintf("%s.len", base_name)
                                  : xasprintf("%s->len", base_name);
    if (e->as.slice.inclusive)
        end = xasprintf("(%s + 1)", end);
    int seq_id = cg->tmp_id++;
    start = sequence_one(seq_id, 0, map_type("int"), start, &prelude);
    end = sequence_one(seq_id, 1, map_type("int"), end, &prelude);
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
    hold_exprs(cg, e->as.list.elems, n, 0);
    for (int i = 0; i < n; i++) {
        const char *ti = infer_type(cg, e->as.list.elems[i]);
        char *el = gen_expr(cg, e->as.list.elems[i]);
        el = maybe_cast(cg, t0, ti, el);
        /* A constant has no evaluation order to keep: it goes straight
         * into the initializer, so a table of numbers is not one C
         * temporary per cell. */
        names[i] = sequence_one(is_const_literal(e->as.list.elems[i]) ? -1 : seq_id,
                                i, ec, el, &prelude);
    }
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
        if (type_is_rc_managed(cg, t0) &&
            !expr_is_rc_fresh(cg, e->as.list.elems[i])) {
            sb_append(&sb, xasprintf("({ %s _sl_le = %s; %s((void *)_sl_le); _sl_le; })",
                                     ec, names[i], rc_retain_fn(t0)));
        } else if (type_is_rc_value(cg, t0) &&
                   !expr_is_rc_fresh(cg, e->as.list.elems[i])) {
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
    /* the element kind covers value structs holding references
     * (type_has_gc_roots), not just bare RC pointers */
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
    if (e->hold) {
        /* a borrowed value other code may drop before its last use: read
           with a reference of its own (hold.c) */
        const char *t = infer_type(cg, e);
        e->hold = 0;
        char *v = gen_expr(cg, e);
        e->hold = 1;
        char *n = xasprintf("_sl_hd%d", cg->tmp_id++);
        return xasprintf("({ %s %s = %s; %s%s; })", ctype_of(cg, t), n, v,
                         rc_store_retain(cg, t, n, 0), n);
    }
    if (hold_base_needed(cg, e)) {
        if (e->kind == EX_CALL)
            e->as.call.args[0]->hold = 1;
        else if (e->kind == EX_INDEX)
            e->as.index.base->hold = 1;
        else
            e->as.slice.base->hold = 1;
    }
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
            /* An opt is a value ({ has, v }): `none` allocates nothing. */
            return xasprintf("((%s){ .has = false })",
                             ctype_of(cg, cg->expect));
        }
        {
            char *cb = callback_gen(cg, e);
            if (cb)
                return cb;
        }
        if (generic_fn_value(cg, e))
            return mangle_sig((FuncSig *)e->as.ident.gsig);
        if (!strcmp(e->as.ident.name, "nullptr"))
            return xstrdup("((void *)0)");
        return gen_ident_name(cg, e->as.ident.name, e->line);
    case EX_UNARY: {
        if ((!strcmp(e->as.unary.op, "&") || !strcmp(e->as.unary.op, "&mut")) &&
            through_fixed(cg, e->as.unary.operand)) {
            StrBuf pre;
            sb_init(&pre);
            char *pl = gen_place(cg, e->as.unary.operand, &pre);
            return xasprintf("({ %s&%s; })", pre.data, pl);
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
             * if there was none. The element kind is gen_list's. */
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
            /* lhs is sequenced into _sl_qN before rhs is generated:
             * rhs must never re-observe a partially-evaluated lhs. */
            char *qname = xasprintf("_sl_q%d", id);
            if (is_opt(lt)) {
                char *inner = opt_inner(lt);
                const char *oc = ctype_of(cg, lt);
                const char *ic = ctype_of(cg, inner);
                const char *saved = expect_push(cg, inner);
                const char *rt = infer_type(cg, e->as.binary.rhs);
                char *b = gen_expr(cg, e->as.binary.rhs);
                cg->expect = saved;
                b = maybe_cast(cg, inner, rt, b);
                if ((type_is_rc_managed(cg, inner) || type_is_rc_value(cg, inner))) {
                    char *lh_ret = "";
                    char *rh_ret = "";
                    if (!expr_is_rc_fresh(cg, e->as.binary.lhs)) {
                        lh_ret = type_is_rc_managed(cg, inner)
                            ? xasprintf("%s((void *)_sl_qr%d); ", rc_retain_fn(inner), id)
                            : rc_val_op_str(cg, xasprintf("_sl_qr%d", id), inner, 3);
                    }
                    if (!expr_is_rc_fresh(cg, e->as.binary.rhs)) {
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
            if ((type_is_rc_managed(cg, tv) || type_is_rc_value(cg, tv) ||
                 (expr_is_rc_fresh(cg, e->as.binary.lhs) &&
                  (type_is_rc_managed(cg, tev) || type_is_rc_value(cg, tev))))) {
                char *lh_ret = "";
                char *rh_ret = "";
                char *err_rel = "";
                if (!expr_is_rc_fresh(cg, e->as.binary.lhs)) {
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
                if (!expr_is_rc_fresh(cg, e->as.binary.rhs)) {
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
        if (is_str_concat(cg, e))
            return gen_string_concat(cg, e);
        /* bytes and list concatenation sequence their operands as
         * gen_string_concat above does: embedded directly as sibling
         * arguments, C leaves their relative evaluation order
         * unspecified. Generated and sequenced one at a time, left
         * first. */
        if (!strcmp(op, "+") && is_bytes(lt) && is_bytes(rt)) {
            hold_operands(cg, e);
            const char *bc = ctype_of(cg, "bytes");
            StrBuf prelude;
            sb_init(&prelude);
            int seq_id = cg->tmp_id++;
            char *a = gen_expr(cg, e->as.binary.lhs);
            a = sequence_one(seq_id, 0, bc, a, &prelude);
            char *b = gen_expr(cg, e->as.binary.rhs);
            b = sequence_one(seq_id, 1, bc, b, &prelude);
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
            hold_operands(cg, e);
            const char *ac = ctype_of(cg, lt);
            StrBuf prelude;
            sb_init(&prelude);
            int seq_id = cg->tmp_id++;
            char *a = gen_expr(cg, e->as.binary.lhs);
            a = sequence_one(seq_id, 0, ac, a, &prelude);
            char *b = gen_expr(cg, e->as.binary.rhs);
            b = sequence_one(seq_id, 1, ac, b, &prelude);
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
                                          expr_is_rc_fresh(cg, call->as.call.args[i])));
            }
        }
        move_consume(cg, call);
        /* A joined spawn (the spawner's next act is join_wait on it) runs
         * in place, on this task, inside sl_protect_run: the same join,
         * done or failed by the time join_wait reads it, without a task
         * of its own. Its args stay in this frame for as long as the call
         * runs. */
        char *spawn_loc = spawn_loc_literal(NULL, e->line,
                                            sft ? "<fn>" : name);
        /* A task of its own holds a reference to its join until it has
           finished it (released by the spawn trampoline, or by sl_rt_fail
           when it panics), so dropping the handle early is safe. */
        const char *task_ref =
            xasprintf("sl_retain((void *)_sl_sa%d.join); ", id);
        char *inner = e->as.spawn.joined
            ? xasprintf("({ sl_protect_run(%s_inline, &_sl_sa%d, _sl_sa%d.join); "
                        "_sl_sa%d.join; })",
                        shape->tname, id, id, id)
            : xasprintf(
                  "({ %ssl_rt_active_spawns_inc(); "
                  "sl_task_submit_copy(%s_entry, &_sl_sa%d, sizeof(_sl_sa%d), %s); "
                  "_sl_sa%d.join; })",
                  task_ref, shape->tname, id, id, spawn_loc, id);
        return with_prelude(prelude.data, inner);
    }
    case EX_SWITCH: {
        /* A ({ ... }) statement-expression: the scrutinee runs once
         * into a temp; an if-ladder over the arms assigns the result
         * temp. Labels are validated literals (see infer_type), so
         * int/bool/enum compare with == and str with !strcmp. */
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
        /* an arm's payload bindings are read out of the scrutinee */
        if (is_tagged_enum(cg, st)) {
            int eff = hold_expr_eff(cg, e->as.switch_expr.def);
            for (int i = 0; i < e->as.switch_expr.ncases; i++)
                eff |= hold_expr_eff(cg, e->as.switch_expr.cases[i].value);
            hold_expr(cg, e->as.switch_expr.scrut, eff);
        }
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
         * for pointer types, 0 for everything else -- both safe
         * precisely because the path is unreachable. */
        sb_append(&b, xasprintf("({ %s %s = %s; %s %s = {0}; ",
                                ctype_of(cg, st), svname, sv,
                                ctype_of(cg, t), tname));
        /* an arm can panic while a temporary scrutinee is held */
        int uw_sv = -1;
        uw_tmp_track(cg, &b, &uw_sv, e->as.switch_expr.scrut, st, svname);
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
            StrBuf arm_drops;
            sb_init(&arm_drops);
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
                    if (hold_binding_changed(cg, bn, bt, NULL, sc->value)) {
                        char *cn = sanitize_ident(bn);
                        sb_append(&arm_decls, rc_store_retain(cg, bt, cn, 0));
                        sb_append(&arm_drops,
                                  rc_store_release_old(cg, bt, cn));
                    }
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
            sb_append(&b, xasprintf(") { %s%s = %s; %s} ", arm_decls.data,
                                    tname, v, arm_drops.data));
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
        if (uw_sv >= 0)
            sb_append(&b, uw_tmp_close(cg, uw_sv));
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

