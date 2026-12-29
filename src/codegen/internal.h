#ifndef SLANG_CODEGEN_INTERNAL_H
#define SLANG_CODEGEN_INTERNAL_H

/* Shared internal state and declarations for the codegen module,
 * split across the files in this directory. ../codegen.h remains
 * the public, single-function API the rest of the compiler calls
 * into. */

#include "../ast.h"
#include "../common.h"
#include "../codegen.h"
#include "mir.h"

#include <ctype.h>
#include <stdarg.h>
#include <stdint.h>

/* ------------------------------------------------------------------ */
/* Compile-time state (formerly codegen.c:309-465)                     */
/* ------------------------------------------------------------------ */

typedef struct CG CG;


/* The type parameters bound while an instance's own declaration is being
 * canonicalized. canon_type answers a bare parameter name with the bound
 * CANONICAL type and returns it as-is: re-resolving text would fail, since a
 * canonical name such as `main.App` does not resolve from inside another
 * package. */
typedef struct {
    const char *names[MAX_TYPE_PARAMS];
    const char *types[MAX_TYPE_PARAMS];
    int n;
} TypeEnv;

/* ------------------------------------------------------------------ */
/* User-defined structs                                                */
/* ------------------------------------------------------------------ */

typedef struct {
    char *canonical;     /* "pkg.Name" — the slang-level type identity */
    char *pkg;
    char *name;          /* simple name within its package */
    int is_pub;
    int is_gc;
    int is_extern;       /* 'extern struct': C's layout, C field types */
    char *cname;         /* and its name in C, "struct tm" */
    int type_id;         /* 1-based index into sl_tritier_type_table[] */
    int is_cyclic;       /* 1 if reachable from itself in the type graph */
    int is_traced;       /* the same, following channels and joins too */
    char **fields;
    const char **ftypes; /* canonical slang field types */
    char **ftags;        /* raw struct tag per field, or NULL */
    char **json_names;   /* wire name per field (defaults to fields[i]; NULL if skipped) */
    int *json_omit;      /* 1 if omitempty */
    int *json_skip;      /* 1 if json:"-" */
    int nfields;
    char **lts;
    int nlts;
    int line;
    const char *file; /* source file of the declaration */
    int inst;            /* an instance of a generic struct: its fields were
                            canonicalized when it was made, not in pass 2 */
    struct StructTmpl *tmpl; /* the template it came from, for its methods */
    TypeEnv env;             /* its type parameters, bound */
} StructDef;


/* A generic struct declaration: `struct Box[T] { v: T }`. Not a type by
 * itself, so it lives in its own table and every pass that walks `structs`
 * sees only real, fully-typed structs. Its field types stay as written
 * (mentioning the parameters); each instance canonicalizes them afresh with
 * the parameters bound. */
typedef struct StructTmpl {
    char *pkg;
    char *name;
    int is_pub;
    int is_gc;
    int type_id;         /* 1-based index into sl_tritier_type_table[] */
    int is_cyclic;       /* 1 if reachable from itself in the type graph */
    int is_traced;       /* the same, following channels and joins too */
    char **tparams;
    int ntparams;
    char **fields;
    char **ftypes;       /* as written; never canonicalized */
    char **ftags;        /* raw struct tag per field, or NULL */
    char **json_names;   /* parsed wire name per field (NULL if skipped) */
    int *json_omit;      /* 1 if omitempty */
    int *json_skip;      /* 1 if json:"-" */
    int nfields;
    int line;
    /* `impl Box[T]`: the method declarations, as written. Each instance
     * gets its OWN re-parsed copy, made the first time that instance is
     * asked for that method -- so a method that does not type-check for
     * some T is fine as long as nobody calls it for that T. */
    Package *owner;      /* the package, for the body walks */
    FuncDecl **methods;
    int nmethods;
    char **mparams;      /* the impl block's own parameter names */
    int nmparams;
    int impl_line;
} StructTmpl;


typedef struct {
    StructTmpl **items;
    int count;
    int cap;
} TmplTable;


/* Entries are individually allocated and the table holds POINTERS to them.
 * A StructDef * or FuncSig * handed out by struct_find_* / sig_find_* /
 * method_find stays valid however many more entries are added later: a
 * generic instance is appended in the middle of type-checking, while callers
 * up the stack still hold pointers into these tables. With the entries stored
 * by value, that append would xrealloc them out from under those callers. */
typedef struct {
    StructDef **items;
    int count;
    int cap;
} StructTable;

/* ------------------------------------------------------------------ */
/* User-defined enums                                                  */
/* ------------------------------------------------------------------ */

typedef struct {
    char *canonical;   /* "pkg.Name" */
    char *pkg;
    char *name;        /* simple name within its package */
    int is_pub;
    char **variants;   /* variant names, in declared order */
    char ***v_types;   /* canonical payload type names per variant, or NULL */
    int *v_ntypes;     /* payload field count per variant (0 = unit variant) */
    int has_payload;   /* 1 if any variant carries a payload */
    int body_state;    /* 0 unvisited, 1 visiting, 2 emitted (cycle/topo sort) */
    int32_t *values;   /* resolved ordinal/tag per variant, parallel array */
    int nvariants;
    int line;
} EnumDef;

typedef struct {
    EnumDef *items;
    int count;
    int cap;
} EnumTable;

/* ------------------------------------------------------------------ */
/* Symbol tables                                                       */
/* ------------------------------------------------------------------ */

typedef struct {
    char *name;
    const char *slang;
    const char *ctype;
    int drop;
    int rc_owned;
    int uw_idx;      /* its slot in the function's panic-unwind frame, or -1 */
    int stack;
    int moved;
    int scope_depth;
    int defer_id;
} VarSym;

typedef struct {
    VarSym *items;
    int count;
    int cap;
} VarTable;

typedef struct WaitNote WaitNote; /* callback.c, as are these two */
typedef struct Callback Callback;
typedef struct CallbackUse CallbackUse;

typedef struct FuncSig {
    char *name;
    char *pkg;               /* owning package name */
    const char *ret_slang;   /* NULL => void */
    const char **param_slang;
    int nparams;
    int is_pub;
    int is_extern;            /* 'extern fn': calls the bare C symbol */
    int xvariant;             /* extern fn: 0, or N for the Nth other
                                 signature the same C function has */
    int is_blocking;          /* 'blocking extern fn': on a thread of its
                                 own while the task parks */
    const char *method_of;   /* canonical struct name for methods, else NULL */
    char **lts;
    int nlts;
    int line;
    const char *file;         /* source file of the declaration */
    /* An instance of a generic FUNCTION: "pkg.first[int]", the same kind
     * of key a generic struct's canonical name is. Never set together
     * with method_of, which a generic struct's own method instances use
     * instead. mangle_sig hashes it into the C symbol, the same way
     * mangle_struct hashes a struct instance's canonical name, so two
     * instantiations of one function never share a name. */
    const char *inst_key;
    /* A leaf (compute_leaf_fns): its body cannot allocate, park, loop or
     * call anything but builtins and leaf natives, so it reaches no
     * checkpoint. */
    int leaf;
    /* Interprocedural escape summary (compute_escape, escape.c):
     * bit i == 1 => parameter i (0 <= i < 64) never escapes this function.
     * param_no_retain: bit i == 1 => parameter i also never triggers
     * sl_retain/sl_release inside this function, so Tier 1 stack objects
     * can be passed directly without a Tier 2/3 header. */
    uint64_t param_no_escape;
    uint64_t param_no_retain;
    int has_arena_allocs; /* 1 if body has any ESC_ARENA local */
    WaitNote *notes; /* what its body calls and where it waits (callback.c) */
    int nnotes, notes_cap;
} FuncSig;

/* One instance of a generic method: a body no package declares, which
 * every pass must nonetheless visit. The cursor in funcs.c yields these
 * after the declared functions, with `env` installed, so a pass reaches
 * them without knowing generics exist. */
typedef struct {
    Package *pkg;
    FuncDecl *fn;
    FuncSig *sig;
    TypeEnv env;
    const char *recv;    /* the instance the method belongs to */
    const char *note;    /* "pkg.Box[int].get", for errors in its body */
    int line;            /* where it was first requested */
} FuncInst;

typedef struct {
    FuncInst **items;
    int count;
    int cap;
} FuncInstTable;

/* One row of a CGCache. `key` is a private copy of the lookup key (the
 * caller's strings are often stack or per-call allocations); `val` is
 * either a real table pointer or a negative row (see core.c). */
typedef struct {
    char *key;
    void *val;
} CGCacheEnt;

/* Open addressing, linear probing, never shrunk and freed only by
 * cg_lookup_reset (every append to a decl table clears the caches; they
 * grow again row by row as their keys are asked for). cap==0 means
 * untouched. */
typedef struct {
    CGCacheEnt *rows;
    int cap;
    int count;
} CGCache;

/* A generic function declaration: `fn first[T](xs: [T]) -> T { ... }`.
 * Not callable itself -- calling its name triggers unification against
 * the call's arguments (and, for a parameter only the return type
 * mentions, against cg->expect), which produces an instance the same
 * way a generic struct's instance is produced from its type arguments. */
typedef struct {
    char *pkg;
    Package *owner;
    FuncDecl *decl;    /* tparams, param_types and ret_type as written;
                          re-parsed per instance, like a method template */
    int is_pub;
    int line;
} FuncTmpl;

typedef struct {
    FuncTmpl **items;
    int count;
    int cap;
} FuncTmplTable;

typedef struct {
    FuncSig **items;   /* pointers, for the same reason as StructTable */
    int count;
    int cap;
} SigTable;

/* One 'import "path"' binding: within the owning package, `alias`
 * refers to the package named `target`. */
typedef struct {
    char *owner;
    char *alias;
    char *target;
} ImportBind;

typedef struct {
    ImportBind *items;
    int count;
    int cap;
} ImportTable;

typedef struct {
    char *name;
    char *pkg;
    const char *slang;
    int is_pub;
} GlobSym;

typedef struct {
    GlobSym *items;
    int count;
    int cap;
} GlobTable;

/* Monomorphized instantiations of the generic option/result types:
 * one C struct per distinct set of type parameters used. */
typedef struct {
    char *inner; /* canonical slang type T of opt[T] */
    char *cname; /* C typedef name, e.g. sl_opt_str */
    /* 0 = not emitted, 1 = in progress, 2 = emitted (opts are held by
     * value, so bodies go in dependency order like results') */
    int body_state;
    int is_native; /* 1 when needed by native runtime packages */
} OptInst;

typedef struct {
    OptInst *items;
    int count;
    int cap;
} OptTable;

typedef struct {
    char *tv;    /* canonical slang value type T of result[T,E] */
    char *te;    /* canonical slang error type E */
    char *cname; /* C typedef name, e.g. sl_res_int_str */
    /* Value-type body emission state (pointer-type bodies need no
     * ordering: they only hold pointers). 0 = body not yet emitted,
     * 1 = emission in progress (re-entry is a by-value cycle),
     * 2 = emitted. See emit_struct_and_value_res_types in program.c. */
    int body_state;
    int is_native; /* 1 when needed by native runtime packages */
} ResInst;

typedef struct {
    ResInst *items;
    int count;
    int cap;
} ResTable;

/* One distinct fn(...) -> R instantiation. Unlike opt/result these
 * describe no storage of their own -- the value is a bare C function
 * pointer -- but they still need a typedef, because C function-pointer
 * declarators put the name INSIDE the type ("R (*f)(A)") and every
 * emitter here builds declarations as "<ctype> <name>". */
typedef struct {
    char *slang; /* canonical slang type, e.g. fn(int,str)->bool */
    char *cname; /* C typedef name, e.g. sl_fn_0 */
} FnInst;

typedef struct {
    FnInst *items;
    int count;
    int cap;
} FnTable;

/* One args-struct + pthread trampoline per distinct spawned target
 * function (shared across every 'spawn' call site targeting it). */
typedef struct {
    char *pkg;    /* target function's owning package */
    char *name;   /* target function's simple name */
    char *fntype; /* set instead when spawning a function VALUE: the
                     shape is keyed by fn type, and the target travels
                     in the args struct rather than being a fixed C
                     symbol baked into the trampoline */
    /* The signature this shape was built from, kept rather than looked
     * up again by (pkg, name) when the trampoline is emitted: an
     * instance of a generic function shares its name with every other
     * instance, so sig_find_in deliberately cannot find it. NULL for a
     * function-value shape, which recovers its signature from fntype. */
    FuncSig *sig;
    char *sname;  /* C struct type name, e.g. sl_spawn_args_main_handle */
    char *tname;  /* C trampoline function name */
} SpawnShape;

typedef struct {
    SpawnShape *items;
    int count;
    int cap;
} SpawnTable;

/* One json.decode/json.encode codec per distinct composite slang type
 * (struct/opt/list/map) reached from a json.decode or json.encode
 * call site. Scalar leaf types go through fixed runtime helpers
 * instead (see json_dec_fn/json_enc_fn in pkg_json/dispatch.c) so
 * they never need an entry here. */
typedef struct {
    char *slang_type; /* canonical slang type this codec is for */
    char *dec_name;   /* C decode function name, or NULL if unneeded */
    char *enc_name;   /* C encode function name, or NULL if unneeded */
} JsonInst;

typedef struct {
    JsonInst *items;
    int count;
    int cap;
} JsonTable;

/* Compiler-backed pg.rows_as: one row decoder and cell codec per type. */
typedef struct { char *type; char *rows_type; char *name; } PgRowsInst;
typedef struct { PgRowsInst *items; int count, cap; } PgRowsTable;
typedef struct { char *type; char *name; } PgCellInst;
typedef struct { PgCellInst *items; int count, cap; } PgCellTable;

/* One inspect(x) printer per distinct composite slang type reached
 * from an inspect call site. Scalar leaf types go through fixed
 * runtime helpers instead (see inspect_fn in inspect.c) so they
 * never need an entry here. */
typedef struct {
    char *slang_type; /* canonical slang type this printer is for */
    char *fn_name;    /* C printer function name */
} InspectInst;

typedef struct {
    InspectInst *items;
    int count;
    int cap;
} InspectTable;

typedef struct {
    int id;
    int line;
    Stmt *stmt;
    int is_print;       /* 1 = print, 2 = println */
    int is_method_expr; /* 1 = EX_METHOD, 0 = EX_CALL */
    int has_cal;        /* EX_CALL with callee expr / fn field / fn var */
    int has_recv;        /* EX_METHOD or dotted method/arena/link/trip */
    int recv_by_addr;    /* 1 for value/arena/link receiver captured via &x */
    int recv_drop_after; /* 1 for rvalue receiver needing drop after call */
    int is_send_static;  /* 1 for link.send_static(bytes_lit, until) */
    char *callee_name;
    char *method_name;
    const char *cal_ty;
    const char *recv_ty;
    const char **arg_tys;
    int nargs;
    const char *ret_ty;
    char **borrow_vars;
    const char **borrow_tys;
    int nborrows;
} DeferInfo;

struct CG {
    StrBuf *out;
    int indent;
    VarTable vars;
    int *var_scopes;
    int var_scope_sp;
    int var_scope_cap;
    SigTable sigs;
    GlobTable globs;
    ImportTable imports;
    StructTable structs;
    TmplTable tmpls;
    FuncTmplTable ftmpls;
    FuncInstTable finsts;
    /* Hot-path lookup caches over the tables above (src/codegen/core.c).
     * The scans were the frontend's cost on big programs (about half the
     * samples on say's run sat in these scans or in the strcmps under
     * them). One row per distinct key; everything invalidates at once --
     * see cg_lookup_reset, called from every site that appends a
     * StructDef or FuncSig, because instances register only when first
     * asked for: a miss today can hit tomorrow, so a cached "no" may not
     * outlive an append that could turn it into a hit. */
    CGCache struct_map;     /* canonical -> StructDef *      (struct_find_canon)  */
    CGCache sig_map;        /* pkg/name    -> FuncSig *      (sig_find_in)        */
    Block *fn_body;         /* the body being generated, or NULL         */
    CGCache hold_map;       /* pkg/name, or /name for a method or field ->
                               HoldName * (hold.c)                       */
    CGCache method_map;     /* pkg/of/name -> FuncSig *      (method_find hits)   */
    CGCache drop_map;       /* type spelling -> type_needs_drop result            */
    CGCache copy_map;       /* type spelling -> type_is_copy result               */
    CGCache gc_ptr_map;     /* type spelling -> type_is_gc_ptr result             */
    CGCache elem_cycle_map; /* type spelling -> elem_hdr_flags result, plus one   */
    int rt_headers_only;    /* emit_runtime_file: the headers, not the code       */
    int runtime_untraced;   /* the runtime was emitted with SL_ANY_TRACED 0       */
    int any_traced;         /* some type of the program can be in a cycle         */
    CGCache gc_roots_map;   /* type spelling -> type_has_gc_roots result          */
    CGCache import_map;     /* cur_pkg/alias -> target pkg   (import_try)         */
    CGCache struct_pkg_map; /* pkg/name      -> StructDef *  (struct_find_in_pkg) */
    CGCache glob_map;       /* pkg/name      -> index + 2    (glob_find)          */
    CGCache enum_map;       /* canonical     -> index + 1    (enum_find_canon)    */
    CGCache res_map;        /* tv\x01te      -> index + 1    (res_cname)          */
    CGCache fn_type_map;    /* slang fn type -> index + 1    (fn_cname)           */
    CGCache ctype_map;      /* slang type    -> index + 1    (ctype_of)           */
    const char **ctype_vals;
    int nctype_vals, ctype_vals_cap;
    int insts_frozen;   /* set once the passes after the dry run have run:
                           a new instance from here on would never be
                           walked by them (see codegen_program) */
    int decls_done;     /* set once collect_decls has registered all sigs */
    int sig_map_full;   /* 1 once sig_map holds every non-instance sig */
    int dry_done;       /* set after the dry run finishes without errors */
    int dry_skip_emit;  /* dry run: skip C text formatting, estimate bytes */
    size_t dry_est_bytes;
    /* What generic instances cost, measured in the real run: the C their
     * bodies emitted, per template, against the program's own C (the
     * runtime excluded). For the instance warning in codegen_program. */
    size_t prog_c_start, inst_c_bytes;
    struct InstCost {
        char *tmpl;  /* "zokor.rows_as", "zokor.Router[..].websocket" */
        int count;
        size_t bytes;
    } *inst_costs;
    int ninst_costs, inst_costs_cap;
    TypeEnv *tenv;      /* parameters in scope, or NULL */
    int inst_depth;     /* generic instances currently being built */
    EnumTable enums;
    OptTable opts;
    ResTable res;
    FnTable fns;
    SpawnTable spawns;
    JsonTable json;
    PgRowsTable pg_rows;
    PgCellTable pg_cells;
    InspectTable inspect;
    const char *expect; /* expected type while inferring none/ok/err */
    const char *cur_ret;  /* slang return type of enclosing function */
    const char *cur_pkg;
    /* The main package and its top-level statements, for the hint when a
     * function names one of the program's top-level `let`s. */
    const char *main_pkg;
    Block *main_body;
    /* Package functions that never return (compute_noreturn): every path
     * ends in exit, panic or another such call. noret_fn is the function
     * being analysed while the table is built, NULL afterwards. */
    const char **noret_pkg;
    const char **noret_name;
    int nnoret;
    FuncDecl *noret_fn;
    const char *cur_func;
    FuncSig *cur_sig; /* NULL outside a function */
    int in_function;
    /* The function being generated is a leaf (compute_leaf_fns): it
     * promises its callers no checkpoint (gen_function checks). */
    int in_leaf_fn;
    int collect_errors; /* dry run: an error in one function is reported and
                           the next is still checked (gen_function_checked) */
    int tmp_id;
    /* Whether codegen is inside a loop at all: break/continue outside
     * one are errors. Saved and restored around each loop's body, like
     * cg->expect and cg->cur_ret. */
    int loop_depth;
    /* The loop whose leaf eligibility stmt.c is deciding, so a `+` can
     * tell numeric operands from a concat without infer_type: the body
     * names every binding that could shadow an outer variable, and a
     * range loop's own variable (not yet declared then) is an int. Both
     * NULL outside that check. */
    Block *leaf_body;
    const char *leaf_range_var;
    /* Set by expr_is_leaf when a leaf it accepted allocates (a slice, a
     * bytes literal). Such a loop keeps its per-iteration poll: without
     * it nothing would run the collections its allocations request. */
    int leaf_allocs;
    /* break/continue targets: the nesting of loops (kind 0) and
     * switches (kind 1) currently open in codegen. ST_BREAK targets
     * the innermost entry -- a loop entry emits the existing C
     * `break`, a switch entry a `goto` to that switch's end label.
     * The end label is only emitted when some break actually used it
     * (break_used), keeping -Wall clean. ST_CONTINUE targets the
     * nearest loop entry. loop_depth keeps its loop-only meaning.
     * switch_depth mirrors break_len's
     * switch entries for quick checks. */
    int *break_kind;
    char **break_end;
    int *break_used;
    int *break_var_base; /* cg->vars.count where the loop/switch body starts */
    int break_len, break_cap;
    int switch_depth;
    char **nat_pkgs; /* names of natively-implemented imported packages */
    int nnat;
    int want_tls; /* set once a net.tls_* function is type-checked */
    int want_quic; /* set once a net.quic_* function is type-checked */
    int want_x509; /* set once a crypto.x509_* function is type-checked */
    int want_dns; /* set once a net DNS-record lookup is type-checked */
    int in_extern_struct; /* a fixed array may be written here */
    char **fixed;  /* the fixed array types in use (is_fixed) */
    int nfixed, fixed_cap;
    unsigned char *fixed_done; /* its C struct is emitted */
    int want_blocking; /* set once a blocking extern fn is declared */
    Callback **callbacks; /* the functions named for C to call */
    int ncallbacks;
    CallbackUse *cb_uses; /* where one is given to a plain extern fn */
    int ncb_uses;
    int nexports; /* extern fns with a body (export.c) */
    int want_shutdown; /* set once proc.shutdown_requested is type-checked:
        the program handles SIGINT/SIGTERM itself (see program.c's main) */
    int want_json; /* set once a json.decode/json.encode is type-checked */
    int want_inspect; /* set once inspect() is type-checked */
    int want_link; /* set once link_* / link methods are type-checked */
    int want_fswatch; /* set once os.watch is type-checked */
    int want_compress_ext; /* bitmask: 2=zstd, 4=brotli, 8=lz4 */
    int stack_box;
    int arena_box;
    int cur_fn_arena_mark;     /* >= 0 if current function has a Tier 2 arena mark */
    int uw_on;                 /* the function being generated registers owned locals (uw_register) */
    int uw_max;                /* slots its panic-unwind frame needs */
    int uw_tmp_top;            /* slots open temporaries hold (uw_tmp_open) */
    int *uw_tmp_prev;          /* by slot: uw_tmp_top before that temporary was opened */
    int cap_uw_tmp_prev;
    int uw_defer;              /* its defers live in a struct a panic runs them from (slot 0) */
    int *break_arena_mark;     /* parallel to break_kind: >= 0 if loop has arena mark */
    MirTable mirs;
    DeferInfo **fn_defers;
    int fn_ndefers;
    int fn_defer_cap;
    int in_defer_cleanup;
    int split_emit_mode; /* 0 = single-TU, 1 = rt_out, 2 = prog_out, 3 = dev_units */
    StrBuf *hdr;         /* shared header buffer when split_emit_mode == 3 */
    DevUnits *dev_units; /* sharded units output when split_emit_mode == 3 */
    size_t dev_unit_target;
    size_t dev_unit_pkg_min;
    /* RC-value container element types (elem_trace_flag): entry i is
       element kind SL_ELEM_VAL + i, emitted by emit_elem_ops_table. */
    char **elem_val_types;
    int n_elem_val, cap_elem_val;
    int elem_val_emitted;  /* entries emit_elem_ops_table wrote */
    /* Types a panic drops through a generated function (an own box, an
       arena, a link, a value struct holding one): uw_drop_kind's list,
       emitted with the element table. */
    char **uw_drop_types;
    int *uw_drop_stack;
    int n_uw_drop, cap_uw_drop;
    int uw_drop_emitted;
};

#define DEV_UNIT_TARGET (140u * 1024u)
#define DEV_UNIT_PKG_MIN (48u * 1024u)

static inline StrBuf *cg_use_hdr(CG *cg) {
    StrBuf *prev = cg->out;
    if (cg->split_emit_mode == 3 && cg->hdr)
        cg->out = cg->hdr;
    return prev;
}

/* C typedef name for a distinct opt[T] instantiation. */

/* ------------------------------------------------------------------ */
/* Native-package function signatures (formerly codegen.c:950-964)      */
/* ------------------------------------------------------------------ */

/* Signatures of the compiler-provided functions in each native
 * package with a fixed call signature (every native package except
 * json -- see pkg_json/dispatch.c). ret == NULL means void. Each
 * argument's expected category drives both the type check below and
 * (indirectly, via is_rawptr/is_bytes/is_str exclusions) native_gen's
 * marshaling -- add a new NA_* kind here rather than special-casing
 * a function name/index pair the way this table used to. Each
 * package owns its own table in its own pkg_<name>/sigs.c; native.c
 * searches across all of them. */
typedef enum {
    NA_INT,       /* marshaled as i32 (time: as int) -- back-compat default */
    NA_STR,
    NA_BYTES,
    NA_RAWPTR,
    NA_STR_FAULT, /* str, or a fault converted to str at the call site */
    NA_I64,       /* full-width int: marshaled as long long, not truncated */
    NA_F64,       /* float: marshaled as double (int widens in) */
    NA_ARR_STR,   /* a [str] list, marshaled as sl_arr *. The only
                     aggregate a native function takes; strings.join
                     needs it to be the inverse of strings.split. */
    NA_ARR_I32,   /* an [i32] list (fds), marshaled as sl_arr *. proc.spawn_fds */
    NA_ARR_BYTES, /* a [bytes] list, marshaled as sl_arr *. strings.join_bytes
                     is the bytes counterpart of strings.join. */
    NA_WIRE,      /* an arena `wire` view: passed as sl_wire by value, no
                     allocation. Lets a native read directly out of the
                     caller's buffer (http head scan, wire-range str copy)
                     instead of via an intermediate bytes. */
    NA_NUM,       /* math: any numeric type, T. Every NA_NUM* argument of
                     one call shares T, and a return of "@" is T
                     (pkg_math/dispatch.c). */
    NA_NUM_INT,   /* math: T, which must be an integer type */
    NA_NUM_FLT,   /* math: T, a float type (an integer argument makes T
                     `float`) */
    NA_VEC,       /* math/vec: a [float] or an [f32], marshaled as sl_arr *.
                     Every NA_VEC argument of one call shares the element
                     type, which picks the kernel (_f64 or _f32). */
    NA_UNTIL,     /* an `until` deadline: marshaled as sl_until (int64_t).
                     Deliberately NOT int-compatible -- a deadline is an
                     absolute monotonic instant, and silently accepting a
                     duration would park until 1970 rather than for 5s. */
} NatArgKind;

typedef struct {
    const char *pkg, *name;
    int nargs;
    NatArgKind argkinds[6];
    const char *ret;
    int is_tls; /* needs OpenSSL: gates TLS_RUNTIME + -lssl -lcrypto */
} NatSig;

int native_sigs_of(const char *pkg, const NatSig **out, int max);
int native_is_leaf(const char *pkg, const char *name);
int native_leaf_call(CG *cg, Expr *e);

/* ------------------------------------------------------------------ */
/* Per-package signatures and embedded runtime C source. Each native
 * package lives entirely under src/codegen/pkg_<name>/: its NatSig
 * table (if any) in sigs.c, its embedded runtime in runtime*.c. */
/* ------------------------------------------------------------------ */

extern const NatSig TIME_SIGS[]; /* src/codegen/pkg_time/ */
extern const int TIME_SIGS_LEN;

extern const NatSig NET_SIGS[]; /* src/codegen/pkg_net/ */
extern const int NET_SIGS_LEN;

extern const NatSig PROC_SIGS[]; /* src/codegen/pkg_proc/ */
extern const int PROC_SIGS_LEN;

extern const NatSig FS_SIGS[]; /* src/codegen/pkg_fs/ */
extern const int FS_SIGS_LEN;

extern const NatSig LOG_SIGS[]; /* src/codegen/pkg_log/ */
extern const int LOG_SIGS_LEN;

extern const NatSig CRYPTO_SIGS[]; /* src/codegen/pkg_crypto/ */
extern const int CRYPTO_SIGS_LEN;

extern const NatSig SQL_SIGS[]; /* src/codegen/pkg_sql/ */
extern const int SQL_SIGS_LEN;

extern const NatSig OS_SIGS[];
extern const NatSig STRINGS_SIGS[]; /* src/codegen/pkg_os/ */
extern const int OS_SIGS_LEN;
extern const int STRINGS_SIGS_LEN;

extern const NatSig IO_SIGS[]; /* src/codegen/pkg_io/ */
extern const int IO_SIGS_LEN;

extern const NatSig REGEX_SIGS[]; /* src/codegen/pkg_regex/ */
extern const int REGEX_SIGS_LEN;

extern const NatSig ENCODING_SIGS[]; /* src/codegen/pkg_encoding/ */
extern const int ENCODING_SIGS_LEN;

extern const NatSig COMPRESS_SIGS[]; /* src/codegen/pkg_compress/ */
extern const int COMPRESS_SIGS_LEN;

extern const NatSig MATH_SIGS[]; /* src/codegen/pkg_math/ */
extern const int MATH_SIGS_LEN;

extern const NatSig VEC_SIGS[]; /* src/codegen/pkg_vec/ */
extern const int VEC_SIGS_LEN;

extern const NatSig UNICODE_SIGS[]; /* src/codegen/pkg_unicode/ */
extern const int UNICODE_SIGS_LEN;

/* The 'c' package (pkg_c/dispatch.c). */
const char *c_call_infer(CG *cg, const char *fname, Expr *e);
char *c_call_gen(CG *cg, const char *fname, Expr *e);
const char *c_fn_doc(int i);

/* A math constant (math.pi): its slang type and the C it compiles to. */
typedef struct {
    const char *name, *slang, *c;
} MathConst;
extern const MathConst MATH_CONSTS[];
extern const int MATH_CONSTS_LEN;
const char *math_type_of_args(const NatSig *ns, Expr **args,
                              const char *const *argt, int line);
const char *math_ret_type(const NatSig *ns, const char *t);
const char *math_suffix(const char *t);
int math_takes_at(const char *name);
const MathConst *math_const_find(const char *name);
const NatSig *native_find_sig(const char *pkg, const char *fname);

/* ------------------------------------------------------------------ */
/* Functions (declarations generated from every former 'static' def)   */
/* ------------------------------------------------------------------ */

void cg_error(int line, const char *fmt, ...);
void cg_recover_arm(void *jb);
const char *closest_name(const char *name, const char *const *cands, int n);
const char *did_you_mean(const char *name, const char *const *cands, int n);
const char *suggest_value_name(CG *cg, const char *name);
const char *hint_top_level_let(CG *cg, const char *name);
const char *suggest_function(CG *cg, const char *pkg, const char *name);
const char *suggest_field(StructDef *sd, const char *name);
const char *suggest_method(CG *cg, StructDef *sd, const char *name);
void sb_putc(StrBuf *sb, char c);
void sb_nl(StrBuf *sb);
char *c_string_literal(const char *s);
char *src_loc_literal(const char *file, int line);
char *spawn_loc_literal(const char *file, int line, const char *fn_name);
char *c_bytes_literal(const unsigned char *p, long long len);
char *sanitize_ident(const char *name);
const char *map_type(const char *t);
int is_int(const char *t);
int is_signed_int(const char *t);
int int_rank(const char *t);
int is_flt(const char *t);
int is_num(const char *t);
const char *num_cast_hint(const char *from, const char *to);
int is_str(const char *t);
int is_bytes(const char *t);
int is_rawptr(const char *t);
int is_wire(const char *t);
int is_until(const char *t);
int is_fault(const char *t);
int is_peer(const char *t);
int is_trip(const char *t);
int is_link(const char *t);
int type_is_arena(const char *t);
int type_is_link(const char *t);
int type_is_trip(const char *t);
int type_is_raw_ptr(const char *t);
int is_arr(const char *t);
int is_map(const char *t);
int is_fixed(const char *t);
char *fixed_parts(const char *t, long long *n);
int through_fixed(CG *cg, Expr *e);
void check_ptr_access(CG *cg, const char *t, int in_unsafe, int line);
char *gen_place(CG *cg, Expr *e, StrBuf *prelude);
void check_extern_type(CG *cg, const char *t, int line, const char *what);
void check_extern_field(CG *cg, StructDef *sd, int j);
char *extern_part(const FuncSig *sig, const char *part);
char *extern_sym(const FuncSig *sig);
void check_extern_ret_type(CG *cg, const char *t, int line);
int extern_ret_is_opt_str(const char *ret);
void map_kv(const char *t, char **k, char **v);
int for_in_types(const char *it, int two, const char **t1, const char **t2);
int is_map_key(CG *cg, const char *t);
int is_opt(const char *t);
int is_result(const char *t);
int is_chan(const char *t);
int is_mutex(const char *t);
int is_fn(const char *t);

/* callback.c: slang functions that C calls */
int is_cfn(const char *t);
void check_cfn_type(CG *cg, const char *t, int line);
const char *callback_type(CG *cg, Expr *e);
char *callback_gen(CG *cg, Expr *e);
void refuse_cfn_call(CG *cg, const char *name, const char *t, int line);
void note_callback_arg(CG *cg, FuncSig *sig, Expr *arg);
void note_wait(CG *cg, const char *what, int line);
void note_call(CG *cg, FuncSig *sig, int through_value, int line);
void note_native(CG *cg, const char *pkg, const char *fn, int line);
void check_callbacks(CG *cg);
void emit_callbacks(CG *cg);
const char *fn_may_wait(CG *cg, FuncSig *f);

/* export.c: slang functions C calls by name, and libraries */
Block *program_body(Package *p);
void collect_exports(CG *cg, Package *pkgs, int npkgs);
void check_exports(CG *cg);
void emit_exports(CG *cg);
void lib_header(CG *cg);
char *struct_tag_c(const char *tag);
void check_includes(CG *cg, Package *pkgs, int npkgs);

char *fn_type_of_sig(CG *cg, FuncSig *sig);
const char *fn_var_type(CG *cg, const char *name);
FuncSig *fn_sig_of_type(CG *cg, const char *t, const char *name, int line);
void emit_fn_types(CG *cg);
int fn_parts(const char *t, char ***out, char **ret);
const char *fn_cname(CG *cg, const char *t);
int is_join(const char *t);
const char *res_access(CG *cg, const char *t);

typedef enum {
    TW_NONE = 0,
    TW_REF,
    TW_REFMUT,
    TW_OWN,
    TW_GC,
    TW_PTR,
    TW_RAW,
    TW_RAWMUT
} TypeWrap;

TypeWrap type_wrap(const char *t, char **inner);
char *type_lifetime(const char *t);
int type_is_boxable(CG *cg, const char *t);
int expr_addressable(Expr *e);
const char *expr_shared_ref_base(CG *cg, Expr *e);
int type_is_gc_ptr(CG *cg, const char *t);
int type_has_gc_roots(CG *cg, const char *t);
int type_holds_ref(CG *cg, const char *t);
const char *ref_verb(const char *t);
int type_is_pointer_free(CG *cg, const char *t);
int elem_trace_flag(CG *cg, const char *t);
unsigned elem_hdr_flags(CG *cg, const char *t);
unsigned elem_reaches_own_container(CG *cg, const char *t);
unsigned struct_hdr_flags(StructDef *sd);
char *gc_struct_alloc_expr(CG *cg, StructDef *sd);
void emit_elem_ops_decl(CG *cg);
void emit_elem_ops_table(CG *cg);
void emit_elem_ops_register(CG *cg);
int struct_has_gc_fields(CG *cg, StructDef *sd);
int struct_type_is_gc(CG *cg, const char *t);
const char *struct_access(CG *cg, const char *t);
StructDef *struct_of_type(CG *cg, const char *t);
char *opt_inner(const char *t);
char *chan_elem(const char *t);
char *join_elem(const char *t);
FuncSig *spawn_target(CG *cg, Expr *call, int line);
void result_te(const char *t, char **tv, char **ev);
char *arr_elem(const char *t);
int can_assign(const char *dst, const char *src);
int int_literal_value(Expr *e, long long *out);
int fits_in(const char *t, long long v);
int value_assignable(const char *dst, Expr *src, const char *srct);
/* switch statements/expressions (core.c): kind 1=int, 2=bool, 3=str,
 * 4=enum, 0=not switchable. */
int switch_kind(CG *cg, const char *t);
int switch_validate(CG *cg, const char *scrut_t, Expr ***label_groups,
                    int *group_counts, char ***bindings_arr,
                    int *nbindings_arr, int *has_parens_arr,
                    int ngroups, int has_default, int line);
char *switch_label_c_const(Expr *lb);
const char *promote(const char *lt, const char *rt);
char *maybe_cast(CG *cg, const char *dst, const char *src,
                        char *expr);
const char *opt_cname(CG *cg, const char *inner);
const char *res_cname(CG *cg, const char *tv, const char *te);
SpawnShape *spawn_shape_for(CG *cg, FuncSig *sig);
SpawnShape *spawn_shape_for_fn(CG *cg, const char *fntype);
const char *spawn_fn_type(CG *cg, Expr *call);
void var_push(CG *cg, const char *name, const char *slang);
void var_scope_reset(CG *cg);
void var_scope_push(CG *cg);
void var_scope_pop(CG *cg);
void var_redecl_check(CG *cg, const char *name, int line);
VarSym *var_find(CG *cg, const char *name);
char *sequence_one(int seq_id, int idx, const char *ctype, char *text,
                   StrBuf *prelude);
char *with_prelude(const char *prelude, char *inner);
FuncSig *sig_find_in(CG *cg, const char *pkg, const char *name);
void *cg_cache_get(CGCache *c, const char *key);
void cg_cache_put(CGCache *c, const char *key, void *val);
void cg_cache_clear_one(CGCache *c);
void cg_lookup_reset(CG *cg);
void glob_push(CG *cg, const char *name, const char *pkg,
                      const char *slang, int is_pub);
GlobSym *glob_find(CG *cg, const char *pkg, const char *name);
void import_push(CG *cg, const char *owner, const char *alias,
                        const char *target);
const char *import_try(CG *cg, const char *alias);
const char *import_target(CG *cg, const char *alias, int line);
int is_native_pkg(CG *cg, const char *name);
int want_pkg(CG *cg, const char *name);
const char *expect_push(CG *cg, const char *t);
int c_made_type(CG *cg, const char *t);
int split_dotted(const char *name, char **left, char **right);
char *sanitize_pkg(const char *name);
char *mangle_func(const char *pkg, const char *name);
char *mangle_sig(FuncSig *sig);
FuncSig *sig_of_decl(CG *cg, FuncDecl *f);
char *mangle_glob(const char *pkg, const char *name);
char *path_base(const char *path);
StructDef *struct_find_canon(CG *cg, const char *canon);
StructDef *struct_find_in_pkg(CG *cg, const char *pkg,
                                     const char *name);
char *mangle_struct(const char *canon);

/* generics.c */
void tmpl_register(CG *cg, const char *pkg, Stmt *decl);
void tmpl_register_impl(CG *cg, Package *pkg, Stmt *decl);
FuncSig *method_instantiate(CG *cg, StructDef *sd, const char *name, int line);
void func_tmpl_register(CG *cg, Package *pkg, FuncDecl *f);
FuncTmpl *func_tmpl_find_in_pkg(CG *cg, const char *pkg, const char *name);
FuncSig *generic_call_sig(CG *cg, const char *pkg, const char *name, Expr *e);
FuncSig *generic_value_sig(CG *cg, const char *pkg, const char *name,
                           const char *want, int line);
FuncSig *generic_fn_value(CG *cg, Expr *e);
FuncSig *generic_fn_value_for(CG *cg, Expr *e, const char *want);
int generic_fn_ref(CG *cg, Expr *e, const char **pkg_out,
                   const char **name_out);
StructTmpl *tmpl_find_in_pkg(CG *cg, const char *pkg, const char *name);
const char *generic_canon(CG *cg, const char *t, int line);
void generic_needs_args(CG *cg, const char *pkg, const char *name, int line);
int tenv_lookup(CG *cg, const char *name, const char **type);
const char *structlit_type(CG *cg, Expr *e);
void generic_error_note(const char **canon, int *line);
void generic_note_body(const char *what, int line);
EnumDef *enum_find_canon(CG *cg, const char *canon);
EnumDef *enum_find_in_pkg(CG *cg, const char *pkg, const char *name);
int is_enum(CG *cg, const char *t);
int is_tagged_enum(CG *cg, const char *t);
char *mangle_enum(const char *canon);
void collect_enum_decls(CG *cg, Package *pkgs, int npkgs);
void canon_enum_payloads(CG *cg);
void resolve_enum_refs(CG *cg, Package *pkgs, int npkgs);
void resolve_enum_in_body(CG *cg, const char *pkg, FuncDecl *f);
void emit_enum_fwd_decls(CG *cg);
void emit_enum_body(CG *cg, EnumDef *ed, unsigned char *sstate, int line);
void emit_value_dep(CG *cg, const char *t, unsigned char *sstate, int line);
void emit_enum_tables(CG *cg);
const char *ctype_of(CG *cg, const char *t);
const char *ctype_defer_slot(CG *cg, const char *t);
const char *canon_type(CG *cg, const char *t, int line);
/* funcs.c: the one iterator over every function body a pass must visit. */
typedef struct {
    Package *pkg;            /* the package declaring `fn` */
    FuncDecl *fn;
    FuncSig *sig;
    const char *impl_struct; /* the impl block's struct as written; NULL for a plain function */
    const TypeEnv *tenv;     /* a generic instance's parameters; NULL otherwise */
    int i_pkg, phase, i_fn, i_stmt, i_impl, i_inst; /* position: private to funcs.c */
} FuncCursor;
void func_cursor_init(FuncCursor *c);
int func_cursor_next(CG *cg, Package *pkgs, int npkgs, FuncCursor *c,
                     int with_extern);
void func_cursor_enter(CG *cg, const FuncCursor *c);
void compute_escape(CG *cg, Package *pkgs, int npkgs, int main_index);
int type_is_copy(CG *cg, const char *t);
int type_needs_drop(CG *cg, const char *t);
void compute_moves(CG *cg, Package *pkgs, int npkgs, int main_index);
void compute_borrowck(CG *cg, Package *pkgs, int npkgs, int main_index);
MirPlace *mir_as_place(CG *cg, Expr *e);
/* --warn-races (race.c); does nothing unless asked for. */
void compute_races(CG *cg, int main_index);
void move_consume(CG *cg, Expr *e);
void move_reinit(CG *cg, const char *name);
void emit_drop_flag(CG *cg, const char *name);
void emit_drop_overwrite(CG *cg, const char *name);
void emit_scope_drops(CG *cg, int from);
/* Panic unwinding (move.c): register an owned local in the function's
 * frame once its rc_owned is set; emit what a return must do. */
void uw_register(CG *cg, VarSym *v);
void uw_leave(CG *cg);
void uw_register_drop(CG *cg, const char *name);
/* A call's temporary argument, released after it: registered in the frame
   for the call (uw_tmp_open returns its slot index, or -1), dropped from it
   with the release (uw_tmp_close, given the first index the call opened). */
int uw_tmp_open(CG *cg, StrBuf *prelude, const char *cname, const char *t);
char *uw_tmp_close(CG *cg, int first);
/* uw_tmp_open for `cname` if `e` is a temporary the caller releases after
   the call (rc_is_tmp), keeping the first index opened in *first. */
void uw_tmp_track(CG *cg, StrBuf *prelude, int *first, Expr *e,
                  const char *t, const char *cname);
#define UW_LEAVE_MARK "/*SL_UW_LEAVE*/"
#define CG_HDR_CYCLIC 2u   /* runtime/sl_mem.h SL_HDR_CYCLIC */
#define CG_HDR_TRACED 32u  /* runtime/sl_mem.h SL_HDR_TRACED */
#define CG_SL_ELEM_VAL 16 /* runtime/sl_mem.h SL_ELEM_VAL */

int  expr_is_rc_fresh(CG *cg, Expr *e);
int  struct_has_rc_fields(CG *cg, StructDef *sd);
int  type_is_rc_managed(CG *cg, const char *t);
int  type_is_rc_value(CG *cg, const char *t);
void emit_rc_val_op(CG *cg, const char *expr, const char *t, int mode);
char *rc_val_op_str(CG *cg, const char *expr, const char *t, int mode);

static inline const char *rc_retain_fn(const char *t) {
    return (t && !strcmp(t, "str")) ? "sl_retain_str" : "sl_retain";
}
static inline const char *rc_release_fn(const char *t) {
    return (t && !strcmp(t, "str")) ? "sl_release_str" : "sl_release";
}
static inline const char *rc_share_fn(const char *t) {
    return (t && !strcmp(t, "str")) ? "sl_mark_shared_str" : "sl_mark_shared_deep";
}
/* Heap stores (move.c): see the comment there. */
typedef enum {
    RC_SLOT_LOCAL, /* on this frame, or in raw memory: nobody else's */
    RC_SLOT_IN,    /* inside the heap block `parent` */
    RC_SLOT_REF,   /* behind a &mut: owner unknown until run time */
} RcSlotKind;
RcSlotKind rc_slot_of_name(CG *cg, const char *name, int line, char **parent);
RcSlotKind rc_slot_of_ptr(CG *cg, const char *t);
char *rc_slot_store(CG *cg, const char *t, RcSlotKind kind, const char *parent,
                    const char *slotp, const char *val);
char *rc_slot_share(CG *cg, const char *t, RcSlotKind kind, const char *parent,
                    const char *slotp, const char *val);
char *rc_parent_shared_test(const char *parent);
char *rc_store_retain(CG *cg, const char *t, const char *val, int fresh);
char *rc_store_share(CG *cg, const char *t, const char *parent,
                     const char *val);
char *rc_publish(CG *cg, const char *t, const char *val);
char *rc_store_release_old(CG *cg, const char *t, const char *old);
int rc_is_tmp(CG *cg, Expr *e, const char *t);
char *rc_tmp_release(CG *cg, Expr *e, const char *t, const char *cname);

static inline const char *rc_share_parent_fn(const char *t) {
    return (t && !strcmp(t, "str")) ? "sl_share_str_if_parent_shared"
                                    : "sl_share_if_parent_shared";
}
void emit_drop_ty(CG *cg, const char *cexpr, const char *ty, int stack);
void emit_line(CG *cg, const char *fmt, ...);
int is_builtin_name(const char *name);
FuncSig *method_find(CG *cg, StructDef *sd, const char *name, int line);
const char *infer_ident_name(CG *cg, const char *name, int line);
const char *ctor_infer(CG *cg, Expr *e);
const char *native_check(CG *cg, const char *pkg, const char *fname,
                                Expr *e);
const char *infer_call(CG *cg, Expr *e);
const char *infer_method(CG *cg, Expr *e);
/* What `recv.name(...)` names for a receiver of type `recv_t`: the method's
 * FuncSig (self is param 0), or -- when the struct has a fn-typed FIELD of
 * that name, which wins -- the signature of the function it holds, with
 * *fld set to the field's index and no implicit self. *fld is -1 for a
 * method. Shared by infer_method and gen_method so they cannot disagree. */
FuncSig *method_target(CG *cg, const char *recv_t, const char *name,
                       int line, StructDef **sd_out, int *fld);
const char *infer_binary(CG *cg, Expr *e);
const char *infer_type(CG *cg, Expr *e);
char *gen_ident_name(CG *cg, const char *name, int line);
char *gen_float_literal(double v);
char *panic_at(CG *cg, int line);
char *conv_to_str(CG *cg, const char *t, char *expr);
int str_convertible(CG *cg, const char *t);

/* Drop one redundant outer parenthesis pair from a generated expression
 * so `if ((a == b))` comes out as `if (a == b)` -- see core.c. */
const char *strip_outer_parens(const char *s);
char *gen_string_concat(CG *cg, Expr *e, const char *lt,
                               const char *rt);
char *gen_numeric_binary(CG *cg, Expr *e, const char *result_t);
char *gen_comparison(CG *cg, Expr *e, const char *lt, const char *rt);
char *gen_builtin_call(CG *cg, Expr *e, int *handled);
char *gen_ctor(CG *cg, Expr *e);
char *native_gen(CG *cg, const char *pkg, const char *fname,
                        Expr *e);
char *gen_call(CG *cg, Expr *e);
char *gen_method(CG *cg, Expr *e);
char *gen_maplit(CG *cg, Expr *e, const char *expect_k,
                        const char *expect_v);
char *gen_structlit(CG *cg, Expr *e);
char *gen_index(CG *cg, Expr *e);
char *map_miss_call(CG *cg, const char *k, const char *kname,
                    const char *at);
void index_borrow_refused(CG *cg, Expr *e, int mut, int line);
char *gen_slice(CG *cg, Expr *e);
char *gen_list(CG *cg, Expr *e, const char *expect_elem);
char *gen_expr(CG *cg, Expr *e);
void gen_print_val(CG *cg, const char *t, const char *v, int newline, int line);
void gen_print(CG *cg, Expr *call, int newline);
void gen_stmt(CG *cg, Stmt *s);
void gen_stmts(CG *cg, Stmt **stmts, int count);
void gen_fn_body(CG *cg, Block *b);
DeferInfo *defer_build_info(CG *cg, Stmt *s, int id);
void defer_push_fn(CG *cg, DeferInfo *d);
void defer_register_fn_slots(CG *cg, DeferInfo *d);
void defer_emit_fn_decls_at(CG *cg, size_t decl_at);
/* A function's defers, when it keeps them for a panic (cg->uw_defer): the
   state struct declared at `decl_at` with the #defines naming its fields,
   its definition and the runner's prototype for before the function
   (returned), and the runner itself, emitted at the current position. */
char *defer_uw_fn_decls(CG *cg, size_t decl_at, const char *sym);
void defer_uw_emit_runner(CG *cg, const char *sym);
void defer_collect_fn_defers(CG *cg, Block *b);
void emit_defers_exit(CG *cg);
void defer_add_borrow_var(CG *cg, DeferInfo *d, const char *rname, int line);
int expr_lvalue_for_borrow(Expr *e);
int block_leaves_scope(CG *cg, Block *b);
int call_never_returns(CG *cg, Expr *e);
void compute_noreturn(CG *cg, Package *pkgs, int npkgs);
void compute_leaf_fns(CG *cg, Package *pkgs, int npkgs);

/* Holding a borrowed value while other code runs (hold.c). An `eff` is what
 * that code may do, as the hold_*_eff functions report it. */
void compute_quiet_fns(CG *cg, Package *pkgs, int npkgs);
int hold_expr_eff(CG *cg, Expr *e);
int hold_exprs_eff(CG *cg, Expr **es, int n);
int hold_callee_eff(CG *cg, Expr *call);
int hold_needed(CG *cg, Expr *e, int eff);
void hold_expr(CG *cg, Expr *e, int eff);
void hold_exprs(CG *cg, Expr **es, int n, int tail);
int hold_base_needed(CG *cg, Expr *e);
void hold_over_blocks(CG *cg, Expr *e, Block **bodies, int n);
int hold_block_drops(CG *cg, Block *b);
Expr *hold_value(CG *cg, Expr *e, int eff, StrBuf *pre, StrBuf *post,
                 int *uw_first);
Expr *hold_lent(CG *cg, Expr *place, const char *pt, int eff, StrBuf *pre,
                StrBuf *post, int *uw_first);
Expr *hold_owner(CG *cg, Expr *place, int eff, StrBuf *pre, StrBuf *post,
                 int *uw_first);
Expr *hold_store_base(CG *cg, Stmt *s);
int hold_binding_changed(CG *cg, const char *name, const char *t, Block *b,
                         Expr *e);
int user_leaf_call(CG *cg, Expr *e);
/* The declared plain function a call names, or NULL (a method, an extern,
 * a native, a function value). */
FuncSig *user_fn_of_call(CG *cg, Expr *e);
FuncSig *method_of_call_type(CG *cg, const char *recv_t, const char *mname);
void gen_block(CG *cg, Block *b);
void emit_runtime_file(CG *cg, const char *name);
void emit_guardable_open(CG *cg, const char *ret, const char *name,
                         const char *params, const char *args);
void emit_guardable_close(CG *cg);
void parse_struct_field_tags(const char *sname, int line, char **fields,
                             char **ftags, int nfields,
                             char ***json_names_out, int **json_omit_out,
                             int **json_skip_out);
void emit_prelude(CG *cg);
void sig_register_raw(CG *cg, Package *p, FuncDecl *f,
                             const char *method_of);
void collect_decls(CG *cg, Package *pkgs, int npkgs);
const char *literal_type(CG *cg, Expr *e, int line);
char *gen_const_init(Expr *e);
void emit_globals(CG *cg, Package *pkgs, int npkgs, int main_index);
void emit_struct_fwd_decls(CG *cg);
void emit_struct_and_value_res_types(CG *cg);
void emit_opt_res_forward_decls(CG *cg);
void emit_opt_res_types(CG *cg);
void force_native_result_types(CG *cg);
void emit_native_runtime(CG *cg);
void emit_spawn_trampolines(CG *cg);
void dev_unit_flush(CG *cg);
void dev_unit_maybe_flush(CG *cg, size_t min_bytes);
void gen_prototypes(CG *cg, Package *pkgs, int npkgs);
void gen_function(CG *cg, Package *p, FuncDecl *f);
void gen_whole_program(CG *cg, Package *pkgs, int npkgs,
                              int main_index);

/* ------------------------------------------------------------------ */
/* json.decode / json.encode (src/codegen/pkg_json/dispatch.c)         */
/* ------------------------------------------------------------------ */

/* Returns the C function name that decodes a JSON value into slang
 * type `t` (a canonical type, e.g. from cg->expect). For scalar
 * types this is one of the fixed JSON_RUNTIME helpers; for composite
 * types (struct/opt/list/map[str,_]) it registers (and recursively
 * discovers) a monomorphized codec, to be emitted later by
 * emit_json_codecs. Every function has signature
 * 'bool NAME(sl_json_val *v, <ctype_of t> *out, char **err)'.
 * cg_error()s if `t` cannot be represented in JSON (rawptr, chan[T],
 * result[T,E], or a map with a non-str key). */
const char *json_dec_fn(CG *cg, const char *t, int line);

/* Same as json_dec_fn but for encoding: 'void NAME(<ctype_of t> v,
 * sl_json_sb *out)'. */
const char *json_enc_fn(CG *cg, const char *t, int line);

/* Wraps `val` (a C expression of slang type `t`) with whatever cast
 * its encode function's fixed-width parameter needs (e.g. i32 -> a
 * '(long long)' cast for sl_json_enc_i64); composite/bool/str values
 * pass through unchanged. Used at json.encode's own call site. */
char *json_enc_call_arg(const char *t, const char *val);

/* Emits JSON_RUNTIME (the parser, generic tree, and fixed scalar
 * dec/enc helpers) if cg->want_json. */
void emit_json_runtime(CG *cg);

/* Emits every composite codec registered in cg->json (prototypes
 * first, then bodies, so mutually-recursive struct codecs don't need
 * emission-order tracking). Must run after emit_struct_and_value_res_types and
 * emit_opt_res_types, since codec signatures reference both. */
void emit_json_codecs(CG *cg);

const char *pg_rows_infer(CG *cg, Expr *e);
char *pg_rows_gen(CG *cg, Expr *e);
void emit_pg_rows_runtime(CG *cg);
void emit_pg_rows_codecs(CG *cg);
int json_decode_stack_bytes(CG *cg, const char *t);
const char *json_fast_dec_fn(CG *cg, const char *t);

/* Type-checks a 'json.decode'/'json.encode' call (fname is the part
 * after the dot) and returns its slang return type, exactly like
 * native_check does for the fixed-signature native packages -- but
 * json's functions are generic over T, so they get their own entry
 * point instead of a NatSig row in some pkg_json/sigs.c. */
const char *json_call_infer(CG *cg, const char *fname, Expr *e);

/* Codegens a 'json.decode'/'json.encode' call site; mirrors
 * native_gen. Must run after json_call_infer has been called on the
 * same Expr (via infer_type), same convention as native_gen. */
char *json_call_gen(CG *cg, const char *fname, Expr *e);

/* ------------------------------------------------------------------ */
/* inspect(x) (src/codegen/inspect.c)                                  */
/* ------------------------------------------------------------------ */

/* 1 if `t` renders through a fixed runtime helper (no table entry);
 * 0 if it needs a monomorphized printer. */
int inspect_is_scalar(const char *t);

/* Returns the C function printing slang type `t`: a fixed
 * runtime helper for scalars, otherwise a monomorphized printer
 * registered (and recursively discovered) here and emitted later by
 * emit_inspect_codecs. cg_error()s if `t` has no readable form
 * (channels, mutexes, functions, raw pointers). */
const char *inspect_fn(CG *cg, const char *t, int line);

/* Wraps `val` (a C expression of slang type `t`) with whatever cast
 * its fixed-width scalar helper needs (e.g. i32 -> '(long long)');
 * everything else passes through unchanged. */
char *inspect_call_arg(const char *t, const char *val);

/* One C statement appending the rendering of `val` (slang type `t`)
 * to `sb` at nesting `depth` (both C expressions). */
char *inspect_append_stmt(CG *cg, const char *t, const char *val,
                          const char *sb, const char *depth);

/* Emits runtime/sl_inspect.c if cg->want_inspect. */
void emit_inspect_runtime(CG *cg);

/* Emits every composite printer registered in cg->inspect
 * (prototypes first, then bodies, so mutually-recursive struct
 * printers don't need emission-order tracking). Must run after
 * emit_struct_and_value_res_types and emit_opt_res_types, since printer
 * signatures reference both. */
void emit_inspect_codecs(CG *cg);

#endif /* SLANG_CODEGEN_INTERNAL_H */
