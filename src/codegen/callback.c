/* slang functions that C calls.
 *
 * `extern fn(A) -> R` is the type of a C function pointer. Where one is
 * expected, the name of a slang function stands for its C entry function
 * (sl_cbe_*), written here: it hands the call to sl_rt_callback
 * (runtime/sl_callback.c), which runs the slang function on the worker that
 * made the extern call, or as a new task when C calls from another thread.
 *
 * On the worker, C's frames are on its stack, so the function must not
 * wait. Generating a body records what it calls and where it waits
 * (note_call, note_wait); check_callbacks follows that from each function
 * given to a plain extern fn. */
#include "internal.h"
#include "../diag.h"

#include <string.h>

int is_cfn(const char *t) { return t && !strncmp(t, "extern fn(", 10); }

/* ---- What may wait ------------------------------------------------------- */

struct WaitNote {
    struct FuncSig *callee;  /* a call, or NULL: a wait */
    const char *what; /* "calls chan_recv" */
    int line;
};

static void note(CG *cg, FuncSig *callee, const char *what, int line) {
    FuncSig *f = cg->cur_sig;
    if (!f || cg->dry_done)
        return;
    if (f->nnotes == f->notes_cap) {
        f->notes_cap = f->notes_cap ? f->notes_cap * 2 : 8;
        f->notes = (WaitNote *)xrealloc(f->notes, (size_t)f->notes_cap *
                                                      sizeof(WaitNote));
    }
    f->notes[f->nnotes++] = (WaitNote){callee, what, line};
}

void note_wait(CG *cg, const char *what, int line) {
    note(cg, NULL, what, line);
}

/* `sig` is what the call at `line` resolved to; through_value when it is
 * the type of a function value. */
void note_call(CG *cg, FuncSig *sig, int through_value, int line) {
    if (through_value)
        note_wait(cg, "calls a function value, which may wait,", line);
    else if (sig->is_blocking)
        note_wait(cg, xasprintf("calls blocking extern fn %s", sig->name),
                  line);
    else if (!sig->is_extern)
        note(cg, sig, NULL, line);
}

/* The functions of the native packages that can park the task. A new one
 * missing here still cannot corrupt anything: sl_task_park stops a program
 * that waits inside a callback. pkg is NULL for a builtin. */
void note_native(CG *cg, const char *pkg, const char *fn, int line) {
    static const char *const WAITS[] = {
        "time.sleep", "os.watch_next", "io.read_line", "io.read_all",
        "io.read_secret", "io.read_key", "crypto.argon2id_raw",
        "crypto.argon2id", "crypto.argon2id_verify", "crypto.scrypt",
        "crypto.bcrypt", "crypto.bcrypt_verify",
    };
    static const char *const BUILTINS[] = {
        "chan_send", "chan_recv", "mutex_lock", "join_wait", "link_dial",
    };
    static const char *const NET[] = {
        "accept", "dial", "lookup", "send", "recv", "udp_dial", "udp_addr",
        "tls_accept", "tls_dial", "tls_upgrade", "tls_send", "tls_recv",
        "quic_dial", "quic_accept", "quic_stream_read", "quic_stream_write",
    };
    if (!pkg) {
        for (size_t i = 0; i < sizeof BUILTINS / sizeof BUILTINS[0]; i++)
            if (!strcmp(fn, BUILTINS[i]))
                note_wait(cg, xasprintf("calls %s", fn), line);
        return;
    }
    int waits = !strcmp(pkg, "proc") && !strncmp(fn, "wait", 4);
    if (!strcmp(pkg, "net"))
        for (size_t i = 0; i < sizeof NET / sizeof NET[0]; i++)
            waits |= !strncmp(fn, NET[i], strlen(NET[i]));
    const char *full = xasprintf("%s.%s", pkg, fn);
    for (size_t i = 0; i < sizeof WAITS / sizeof WAITS[0]; i++)
        waits |= !strcmp(full, WAITS[i]);
    if (waits)
        note_wait(cg, xasprintf("calls %s", full), line);
}

static const char *base_name(const char *path) {
    const char *s = path ? strrchr(path, '/') : NULL;
    return s ? s + 1 : path ? path : "?";
}

/* Why `f` may wait, as "it calls work, which calls chan_recv at a.sl:14",
 * or NULL. `seen` ends recursion. */
static const char *why_waits(FuncSig *f, FuncSig ***seen, int *nseen) {
    for (int i = 0; i < *nseen; i++)
        if ((*seen)[i] == f)
            return NULL;
    *seen = (FuncSig **)xrealloc(*seen, (size_t)(*nseen + 1) * sizeof(FuncSig *));
    (*seen)[(*nseen)++] = f;
    for (int i = 0; i < f->nnotes; i++)
        if (!f->notes[i].callee)
            return xasprintf("%s at %s:%d", f->notes[i].what,
                             base_name(f->file), f->notes[i].line);
    for (int i = 0; i < f->nnotes; i++) {
        FuncSig *c = f->notes[i].callee;
        const char *w = c ? why_waits(c, seen, nseen) : NULL;
        if (w)
            return xasprintf("calls %s, which %s", c->name, w);
    }
    return NULL;
}

/* The same, once the dry run has recorded every call. */
const char *fn_may_wait(CG *cg, FuncSig *f) {
    (void)cg;
    FuncSig **seen = NULL;
    int n = 0;
    const char *why = why_waits(f, &seen, &n);
    free(seen);
    return why;
}

/* ---- Naming a function for C --------------------------------------------- */

struct Callback {
    FuncSig *sig;
    const char *type; /* extern fn(..) */
    char *cname;
    const char *why;  /* why it may wait, or NULL */
};

struct CallbackUse {
    Callback *cb;
    FuncSig *to; /* the plain extern fn it is given to */
    const char *file;
    int line;
};

/* A type C can hand to a slang function, or take back from one. */
static void check_part(CG *cg, const char *t, int line, int is_ret) {
    if (is_str(t) || is_bytes(t) || extern_ret_is_opt_str(t))
        cg_error(line,
                 is_ret ? "a callback cannot return %s: C would not know when "
                          "to free it; return a rawptr"
                        : "a callback cannot take %s: what C passes is not a "
                          "slang value; take a rawptr and read it with c.str "
                          "or c.bytes",
                 t);
    check_extern_type(cg, t, line, is_ret ? "callback return" : "callback");
}

void check_cfn_type(CG *cg, const char *t, int line) {
    char **ps, *r;
    int np = fn_parts(t, &ps, &r);
    for (int i = 0; i < np; i++)
        check_part(cg, ps[i], line, 0);
    if (r)
        check_part(cg, r, line, 1);
}

/* A call through a C function pointer: it would need the worker's stack,
 * as an extern fn has, and C to say whether it is still there. */
void refuse_cfn_call(CG *cg, const char *name, const char *t, int line) {
    (void)cg;
    if (is_cfn(t))
        cg_error(line, "'%s' is a C function pointer (%s), which slang cannot "
                       "call; call it from C, in a file linked with 'link "
                       "\"./x.c\"'", name, t);
}

/* The slang function `e` names, or NULL: a variable shadows it. */
static FuncSig *named_fn(CG *cg, Expr *e, const char *want) {
    const char *name = e->as.ident.name;
    FuncSig *g = generic_fn_value_for(cg, e, want);
    if (g)
        return g;
    if (var_find(cg, name))
        return NULL;
    const char *pkg = cg->cur_pkg;
    char *left, *right;
    if (split_dotted(name, &left, &right)) {
        pkg = import_try(cg, left);
        if (!pkg)
            return NULL;
        name = right;
    }
    if (glob_find(cg, pkg, name))
        return NULL;
    FuncSig *f = sig_find_in(cg, pkg, name);
    if (!f || f->method_of || (strcmp(pkg, cg->cur_pkg) && !f->is_pub))
        return NULL; /* the ordinary path says what is wrong */
    return f;
}

/* `e` where an extern fn(..) is expected: the type it has as one, or NULL
 * when it is an ordinary value. Kept on the node, as a generic function's
 * instance is: later passes ask with no expected type. */
const char *callback_type(CG *cg, Expr *e) {
    if (e->kind != EX_IDENT)
        return NULL;
    if (e->as.ident.cb)
        return ((Callback *)e->as.ident.cb)->type;
    if (!is_cfn(cg->expect))
        return NULL;
    if (!strcmp(e->as.ident.name, "nullptr"))
        return cg->expect;
    const char *want = cg->expect;
    const char *as_fn = want + strlen("extern ");
    FuncSig *f = named_fn(cg, e, as_fn);
    if (!f) {
        VarSym *v = var_find(cg, e->as.ident.name);
        if (v && is_fn(v->slang))
            cg_error(e->line, "C cannot call through '%s': a function value "
                              "has no C entry function; name the function "
                              "itself here", e->as.ident.name);
        return NULL;
    }
    const char *have = fn_type_of_sig(cg, f);
    if (strcmp(have, as_fn))
        cg_error(e->line, "'%s' is %s, but C will call it as %s",
                 e->as.ident.name, have, as_fn);
    Callback *cb = NULL;
    for (int i = 0; i < cg->ncallbacks && !cb; i++)
        if (cg->callbacks[i]->sig == f)
            cb = cg->callbacks[i];
    if (!cb) {
        cb = (Callback *)xmalloc(sizeof *cb);
        *cb = (Callback){f, want, NULL, NULL};
        /* C's own function needs no entry: C calls it directly */
        cb->cname = f->is_extern ? extern_part(f, "raw")
                                 : xasprintf("sl_cbe_%s", mangle_sig(f));
        cg->callbacks = (Callback **)xrealloc(
            cg->callbacks, (size_t)(cg->ncallbacks + 1) * sizeof(Callback *));
        cg->callbacks[cg->ncallbacks++] = cb;
    }
    e->as.ident.cb = cb;
    return want;
}

char *callback_gen(CG *cg, Expr *e) {
    if (!callback_type(cg, e))
        return NULL;
    if (!strcmp(e->as.ident.name, "nullptr"))
        return xstrdup("NULL");
    Callback *cb = (Callback *)e->as.ident.cb;
    return xasprintf("((%s)%s)", ctype_of(cg, cb->type), cb->cname);
}

/* A call to `sig` whose argument is `arg`. */
void note_callback_arg(CG *cg, FuncSig *sig, Expr *arg) {
    if (!sig->is_extern || sig->is_blocking || arg->kind != EX_IDENT ||
        !arg->as.ident.cb || cg->dry_done)
        return;
    cg->cb_uses = (CallbackUse *)xrealloc(
        cg->cb_uses, (size_t)(cg->ncb_uses + 1) * sizeof(CallbackUse));
    cg->cb_uses[cg->ncb_uses++] =
        (CallbackUse){(Callback *)arg->as.ident.cb, sig, diag_file, arg->line};
}

/* After the dry run, which recorded every call. */
void check_callbacks(CG *cg) {
    for (int i = 0; i < cg->ncallbacks; i++)
        if (!cg->callbacks[i]->sig->is_extern)
            cg->callbacks[i]->why = fn_may_wait(cg, cg->callbacks[i]->sig);
    for (int i = 0; i < cg->ncb_uses; i++) {
        CallbackUse *u = &cg->cb_uses[i];
        if (!u->cb->why)
            continue;
        diag_file = u->file;
        cg_error(u->line,
                 "callback '%s' may wait: it %s; declare '%s' as 'blocking "
                 "extern fn', or use select with default",
                 u->cb->sig->name, u->cb->why, u->to->name);
    }
}

/* ---- The C entry functions ------------------------------------------------ */

void emit_callbacks(CG *cg) {
    for (int i = 0; i < cg->ncallbacks; i++) {
        Callback *cb = cg->callbacks[i];
        FuncSig *f = cb->sig;
        if (f->is_extern)
            continue;
        const char *ret = f->ret_slang ? ctype_of(cg, f->ret_slang) : "void";
        StrBuf formal, args;
        sb_init(&formal);
        sb_init(&args);
        emit_line(cg, "typedef struct {");
        for (int j = 0; j < f->nparams; j++) {
            const char *ct = ctype_of(cg, f->param_slang[j]);
            emit_line(cg, "    %s a%d;", ct, j);
            sb_append(&formal, xasprintf("%s%s _a%d", j ? ", " : "", ct, j));
            sb_append(&args, xasprintf("%s_a->a%d", j ? ", " : "", j));
        }
        if (f->ret_slang)
            emit_line(cg, "    %s ret;", ret);
        else if (!f->nparams)
            emit_line(cg, "    char none;");
        emit_line(cg, "} %s_a;", cb->cname);
        emit_line(cg, "static void %s_b(void *_p) {", cb->cname);
        emit_line(cg, "    %s_a *_a = (%s_a *)_p;", cb->cname, cb->cname);
        emit_line(cg, "    (void)_a;");
        emit_line(cg, "    %s%s(%s);", f->ret_slang ? "_a->ret = " : "",
                  mangle_sig(f), args.data ? args.data : "");
        emit_line(cg, "}");
        const char *decl =
            xasprintf("%s %s(%s)", ret, cb->cname,
                      f->nparams ? formal.data : "void");
        if (cg->split_emit_mode == 3) {
            StrBuf *prev = cg_use_hdr(cg);
            emit_line(cg, "extern %s;", decl);
            cg->out = prev;
        }
        emit_line(cg, "%s%s {", cg->split_emit_mode == 3 ? "" : "static ",
                  decl);
        emit_line(cg, "    %s_a _a;", cb->cname);
        emit_line(cg, "    memset(&_a, 0, sizeof _a);");
        for (int j = 0; j < f->nparams; j++)
            emit_line(cg, "    _a.a%d = _a%d;", j, j);
        const char *why = "NULL";
        if (cb->why)
            why = c_string_literal(xasprintf(
                "callback '%s' may wait, but C called it on a slang worker: "
                "it %s; declare the extern fn that called it as 'blocking "
                "extern fn'",
                f->name, cb->why));
        emit_line(cg, "    sl_rt_callback(%s_b, &_a, %s);", cb->cname, why);
        if (f->ret_slang)
            emit_line(cg, "    return _a.ret;");
        emit_line(cg, "}");
        emit_line(cg, "");
    }
}
