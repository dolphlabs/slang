#ifndef SLANG_AST_H
#define SLANG_AST_H

/* A generic declaration's type parameters, and a generic type's arguments,
 * are capped: each is a fixed-size slot in the compiler's environment. */
#define MAX_TYPE_PARAMS 8

typedef struct FuncDecl FuncDecl;
struct Token;
typedef struct Type Type;

typedef enum {
    TY_NAMED,
    TY_ARRAY,
    TY_MAP,
    TY_OPT,
    TY_RESULT,
    TY_CHAN,
    TY_JOIN,
    TY_REF,
    TY_REFMUT,
    TY_OWN,
    TY_GC,
    TY_PTR,
    TY_RAW,
    TY_RAWMUT
} TypeKind;

struct Type {
    TypeKind kind;
    char *lt;
    union {
        char *name;
        Type *inner;
        struct { Type *key; Type *val; } map;
        struct { Type *ok; Type *err; } result;
    } as;
};

typedef struct Expr Expr;
typedef struct Stmt Stmt;

typedef struct {
    Stmt **stmts;
    int count;
    int cap;
} Block;

/* One arm of a `select`.
 *   kind 0: `case let v = chan_recv(ch) [when cond] { ... }` (binds `v` to opt[T])
 *   kind 1: `case chan_send(ch, v) [when cond] { ... }` (binds nothing)
 *   kind 2: `case after(ns) [when cond] { ... }` (relative timeout in ns)
 *   kind 3: `case until(deadline) [when cond] { ... }` (`until` deadline)
 * Channel expressions (and send values / timeouts) are evaluated ONCE, before
 * the select blocks -- disabled `when` arms skip ch/val evaluation. */
typedef struct {
    int kind;
    int is_send;
    char *bind;  /* recv arm's binding name; NULL for send or timeout arm */
    Expr *ch;    /* channel (kind 0/1); NULL for timeout arms */
    Expr *val;   /* send value (kind 1) or duration/deadline (kind 2/3) */
    Expr *guard; /* optional `when <bool>` guard, or NULL */
    Block *body;
    int line;
} SelectCase;

/* One `case` arm of a statement `switch`: a list of literal labels
 * sharing one block. `vals` holds the label expressions as parsed
 * (int/str/bool literals, unary-minus ints, or Type.Variant idents --
 * the enum rewrite turns the last into EX_INT before type-checking).
 * A `default` arm is stored separately on the Stmt, not here. */
typedef struct {
    Expr **vals;
    int nvals;
    char **bindings; /* payload variable names (or "_"), NULL when none */
    int nbindings;
    int has_parens;  /* 1 if pattern wrote Variant(...), 0 otherwise */
    Block *body;
    int line;
} SwitchCase;

/* One `case` arm of a `switch` expression: same labels, but a single
 * value expression instead of a block. */
typedef struct {
    Expr **vals;
    int nvals;
    char **bindings;
    int nbindings;
    int has_parens;
    Expr *value;
    int line;
} SwitchExprCase;

/* Expression nodes */
typedef enum {
    EX_INT,
    EX_FLOAT,
    EX_STRING,
    EX_BYTES,
    EX_BOOL,
    EX_IDENT,
    EX_BINARY,
    EX_UNARY,
    EX_CALL,
    EX_CAST,   /* operand as T */
    EX_INDEX,  /* base[index] */
    EX_SLICE,  /* base[start..end] (either end optional) */
    EX_LIST,   /* [a, b, c] */
    EX_MAPLIT, /* {k: v, ...} map literal */
    EX_FIELD,  /* base.field (postfix dot) */
    EX_METHOD, /* recv.name(args) where recv is NOT a bare identifier --
                * `make().m()`, `a.b.c()`, `xs[0].m()`. A bare `p.m()` keeps
                * its dotted-name EX_CALL form (see parse_primary), so the
                * many passes that resolve it via split_dotted are untouched;
                * this is the third shape, for a receiver that is an
                * arbitrary expression. */
    EX_STRUCTLIT, /* Name { field: value, ... } */
    EX_SPAWN,      /* spawn f(args...) as a join[T] expression */
    EX_SWITCH      /* switch scrut { case v { expr } ... default { expr } } */
} ExprKind;

typedef struct Expr Expr;

struct Expr {
    ExprKind kind;
    int line;
    const char *inf_ty; /* memoized slang type, filled by codegen inference */
    /* Set while a C temp already holds this expression's value: gen_expr
       returns the temp's name instead of generating it again (a builtin's
       temporary argument, src/codegen/expr.c: gen_call). */
    const char *c_tmp;
    int in_unsafe;
    void *live_set; /* LiveSet*, filled by the Tier 10 liveness pass
                      * (src/codegen/liveness.c); non-NULL only on
                      * safepoint kinds (EX_CALL, EX_STRUCTLIT, EX_LIST,
                      * EX_MAPLIT -- every GC_malloc call site -- plus
                      * the one EX_IDENT case that also allocates: the
                      * 'none' literal, unlike 'nullptr'). NULL and
                      * unused unless that pass has run. */
    union {
        /* enum_ty is NULL for an ordinary int literal; the resolve_enum_refs
         * pass (src/codegen/enum.c) sets it to the canonical enum type name
         * when it rewrites a `Type.Variant` reference into this node. */
        struct { long long value; int big_u64; const char *enum_ty; } int_lit;
        struct { double value; } float_lit;
        struct { char *value; } str_lit;
        struct { unsigned char *data; long long len; } bytes_lit;
        struct { int value; } bool_lit;
        /* gsig: a generic function named as a value, its instance for
         * the fn type expected there (FuncSig *, set by inference). */
        struct { char *name; void *gsig; } ident;
        struct { char *op; Expr *lhs; Expr *rhs; } binary;
        struct { char *op; Expr *operand; } unary;
        /* `name` names the callee for an ordinary call. `callee` is set
         * instead when the call goes through an arbitrary expression
         * holding a function value -- routes[i].handler(req) -- in which
         * case `name` is NULL. Exactly one of the two is set.
         * `enum_ty` is NULL except when resolve_enum_refs has rewritten a
         * `Type.from_int`/`Type.from_str` call into the internal sentinel
         * name ("__enum_from_int"/"__enum_from_str"); then it names which
         * enum type. */
        struct {
            char *name;
            Expr *callee;
            Expr **args;
            int nargs;
            char *enum_ty;
            int enum_variant; /* variant index when name is "__enum_ctor" */
            /* A generic function call's resolved instance, cached the
             * first time it is asked for -- so a LATER pass, which may
             * revisit this node without the same cg->expect context the
             * original call had (a `let` annotation is only in scope
             * while ITS OWN statement infers its right-hand side), still
             * gets the SAME instance rather than failing to re-derive
             * it. `void *` because FuncSig lives in codegen/internal.h,
             * a layer above this file. */
            void *gsig;
        } call;
        struct { char *ty; Expr *operand; } cast; /* slang type name */
        struct { Expr *base; Expr *index; } index;
        struct {
            Expr *base;
            Expr *start; /* NULL => from the beginning */
            Expr *end;   /* NULL => through the end */
            int inclusive;
        } slice;
        struct {
            Expr **elems;
            int nelems;
            /* An EMPTY literal's type, as infer_type resolved it from
             * the expected type. Codegen reads it here: several sites
             * infer an argument with the expectation pushed and then
             * pop it before generating the argument. */
            const char *resolved;
        } list;
        struct {
            Expr **keys;
            Expr **vals;
            int npairs;
            /* an EMPTY literal's type, as list.resolved */
            const char *resolved;
        } maplit;
        struct { Expr *base; char *name; } field;
        /* `recv` is evaluated exactly once, before the arguments. */
        struct { Expr *recv; char *name; Expr **args; int nargs; } method;
        struct {
            char *tyname;      /* struct name as written: "Point", "pkg.Point",
                                  or with type arguments: "Box[int]" */
            char **fields;
            Expr **vals;
            int nfields;
            /* Set by codegen when `tyname` names a generic struct written
             * WITHOUT type arguments (`Box { v: 1 }`): the canonical
             * instance the arguments were inferred to be. */
            const char *inst;
        } structlit;
        /* joined: set by codegen when the spawning task's very next
         * step is join_wait on this task (`let h = spawn f(..);` then
         * `join_wait(h)`, or `join_wait(spawn f(..))`), so the child is
         * submitted without waking an idle worker: this one runs it
         * as soon as the spawner parks (sl_task_submit_copy_joined). */
        struct { Expr *call; int joined; } spawn;
        struct {
            Expr *scrut;
            SwitchExprCase *cases;
            int ncases;
            Expr *def; /* the `default` value, or NULL */
            /* Resolved by infer_type: the common value type of the arms. */
            const char *resolved;
        } switch_expr;
    } as;
};

/* Statement nodes */
typedef enum {
    ST_LET,
    ST_ASSIGN,
    ST_IF,
    ST_WHILE,
    ST_FOR,
    ST_FOR_IN,
    ST_RETURN,
    ST_BREAK,
    ST_CONTINUE,
    ST_EXPR,
    ST_GUARD_LET, /* guard let x = opt_expr else [|e|] { ... } */
    ST_SPAWN,  /* spawn f(args...) -- submit an sl_task to the M:N pool */
    ST_STRUCT, /* struct Name { field: T, ... } (top level only) */
    ST_ENUM,   /* enum Name { Variant [= N], ... } (top level only) */
    ST_IMPL,   /* impl Name { fn ... } blocks (top level only) */
    ST_UNSAFE, /* unsafe { ... } */
    ST_SELECT,  /* select { case ... { } ... default { } } */
    ST_SWITCH,  /* switch scrut { case v, ... { } ... default { } } */
    ST_IF_LET,  /* if let x = opt_or_result { } [else [|e| | let e = err_of(..)] { }] */
    ST_DEFER    /* defer call(args...) -- function-scoped cleanup */
} StmtKind;

typedef struct Stmt Stmt;

typedef enum {
    ESC_HEAP  = 0, /* Tier 3: owned heap (deterministic RC) */
    ESC_NONE  = 1, /* Tier 1: C stack frame (0 ns alloc/free) */
    ESC_ARENA = 2  /* Tier 2: per-task bump-pointer arena (O(1) rewind) */
} EscTier;

struct Stmt {
    StmtKind kind;
    int line;
    const char *file; /* source file it was parsed from, for diagnostics */
    void *backedge_live_set; /* LiveSet*, filled by the Tier 10 liveness
                               * pass; non-NULL only for ST_WHILE/
                               * ST_FOR/ST_FOR_IN -- the live set at the
                               * loop's back-edge, for Tier 11's future
                               * cooperative preemption checks. NULL and
                               * unused unless that pass has run. */
    union {
        struct {
            char *name;
            char *type_ann; /* slang type name from 'let x: T = ...', or NULL */
            Expr *init;
            int is_pub;
            int stack;
            /* a stack list the function passes on (push, or a call that
               might push): its buffer may move to the heap, so a panic
               must free it (uw_register) */
            int may_grow;
            EscTier esc_tier;
        } let;
        struct {
            Expr *target; /* EX_IDENT or EX_INDEX */
            Expr *value;
        } assign;
        struct {
            Expr *cond;
            Block *then_blk;
            Block *else_blk;
            int from_guard; /* parsed from `guard <cond> else { }`: then_blk
                               is the else body and must leave the scope */
        } if_stmt;
        struct { Expr *cond; Block *body; } while_stmt;
        struct {
            char *name;
            Expr *start;
            Expr *end;
            int inclusive;
            Block *body;
        } for_stmt;
        struct {
            char *name;   /* loop variable */
            char *name2;  /* second variable (map iteration), or NULL */
            Expr *iter;   /* iterable: [T], bytes, or map[K]V */
            Block *body;
        } for_in;
        struct { Expr *value; } ret; /* value may be NULL */
        struct { Expr *expr; } expr_stmt;
        struct {
            char *name;  /* variable to bind the unwrapped value to */
            Expr *expr;  /* expression of type opt[T] or result[T, E] */
            char *err_name; /* optional: else |e| or legacy else let name = err_of(expr) */
            Expr *err_expr;
            int err_line;
            Block *body; /* else block: must exit (return/break/...) */
        } guard_let;
        struct { Expr *call; } spawn; /* EX_CALL to a plain/extern fn */
        struct { Expr *call; void *defer_info; } defer_stmt; /* EX_CALL or EX_METHOD */
        struct { Block *body; } unsafe_blk;
        /* `if let name = expr { then } else |err_name| { else }` (or legacy
           `else let err_name = err_expr`): name is bound in then_blk only,
           err_name (result only) in else_blk only. else_blk may be NULL;
           unlike a guard's, it may fall through. */
        struct {
            char *name;
            Expr *expr;
            Block *then_blk;
            char *err_name;
            Expr *err_expr;
            int err_line;
            Block *else_blk;
        } if_let;
        struct {
            SelectCase *cases;
            int ncases;
            Block *def; /* the `default` arm, or NULL */
        } select_stmt;
        struct {
            Expr *scrut;
            SwitchCase *cases;
            int ncases;
            Block *def; /* the `default` arm, or NULL */
        } switch_stmt;
        struct {
            char *name;
            int is_pub;
            int is_gc;
            char **fields;
            char **ftypes;
            char **ftags;
            int nfields;
            char **lts;
            int nlts;
            char **tparams; /* type parameters: struct Box[T, U] */
            int ntparams;
        } struct_decl;
        struct {
            char *struct_name;
            FuncDecl **funcs;
            int nfuncs;
            char **tparams;  /* impl Box[T]: the parameters, matched by
                                position against the struct's own */
            int ntparams;
        } impl;
        struct {
            char *name;
            int is_pub;
            char **variants;     /* variant names, in declared order */
            char ***v_types;     /* payload type names per variant, or NULL */
            int *v_ntypes;       /* payload count per variant (0 for unit) */
            int has_payload;     /* 1 if any variant carries a payload */
            int *has_explicit;   /* 1 if this variant wrote '= N' itself */
            long long *values;   /* resolved ordinal per variant */
            int nvariants;
        } enum_decl;
    } as;
};

/* Function declarations */
struct FuncDecl {
    char *name;
    char **params;      /* parameter names */
    char **param_types; /* slang type names: "int", "bytes", "[int]", ... */
    int nparams;
    char **lts;
    int nlts;
    char *ret_type;     /* slang type name, or NULL for void */
    Block *body;        /* NULL for 'extern fn' declarations */
    const char *file;   /* source file it was parsed from, for diagnostics */
    int is_pub;         /* exported from its package */
    int is_extern;       /* 'extern fn': no body, calls the bare C symbol */
    int line;
    int sig_idx;        /* 1 + index of its FuncSig in cg->sigs, 0 before
                           registration: a method and a package function
                           may share a name, so a name does not find it */
    /* Where this declaration was parsed from. A method of a generic struct
     * is parsed AGAIN, once per instance, from exactly here: an instance
     * needs its own AST, because every annotation a pass leaves (inf_ty,
     * live_set, the expression-temp keys) is per node and two instances
     * disagree about what `T` is. Re-parsing, rather than cloning, also
     * means a field added to the AST later cannot silently fail to be
     * copied. The token array is never freed (see the loader and main). */
    struct Token *toks;
    int ntoks;
    int tok_pos;        /* index of this declaration's first token */
    char **tparams;     /* fn f[T, U](...): the type parameters, or NULL */
    int ntparams;
};

typedef struct {
    FuncDecl **funcs;
    int nfuncs;
    int fcap;
    Block *main_body;   /* top-level statements (executable only in main pkg) */
    char **import_paths;/* 'import "path"' statements, in order */
    char **import_aliases; /* NULL = bind as path_base(path) */
    int nimports;
    int icap;
    char **link_libs;   /* 'link "name"' statements, in order */
    int nlinks;
    int lcap;
} Program;

#endif /* SLANG_AST_H */