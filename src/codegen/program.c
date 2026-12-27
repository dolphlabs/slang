/* Split out of the original monolithic codegen.c -- see
 * internal.h for the shared CG state and cross-file API. */

#include "internal.h"
#include "../diag.h"
#include "../rtpath.h"

#include <setjmp.h>
#include <string.h>

static void check_declared_lts(char **ok, int n, const char *ty, int line) {
    const char *s = ty;
    while (s && (s = strchr(s, '\''))) {
        const char *e;
        char *name;
        int i, found = 0;
        s++;
        e = s;
        while (*e && (isalnum((unsigned char)*e) || *e == '_'))
            e++;
        name = (char *)xmalloc((size_t)(e - s) + 1);
        memcpy(name, s, (size_t)(e - s));
        name[e - s] = '\0';
        for (i = 0; i < n; i++) {
            if (!strcmp(ok[i], name))
                found = 1;
        }
        if (!found)
            cg_error(line, "use of undeclared lifetime '%s'", name);
        s = e;
    }
}

void emit_runtime_file(CG *cg, const char *name) {
    if (cg->dry_skip_emit) {
        cg->dry_est_bytes += 150000;
        return;
    }
    char *path = slang_runtime_file(name);
    char *src = read_entire_file(path);
    sb_append(cg->out, src);
    size_t n = strlen(src);
    if (n == 0 || src[n - 1] != '\n')
        sb_nl(cg->out);
}

static int g_mem_verify = 0;

void codegen_set_mem_verify(int verify) {
    g_mem_verify = verify;
}

int codegen_get_mem_verify(void) {
    return g_mem_verify;
}

/* Sizes and offsets of the runtime structs that generated code reads and
 * writes directly. A split --dev build compiles the runtime and the program
 * separately, from declarations the two get by different routes; once they
 * disagreed on sl_task (the program's view lacked the Tier 2 arena), and
 * main() allocated the main task 32 bytes short. main() now checks first. */
#define SL_LAYOUT_N 7
#define SL_LAYOUT_INIT                                                     \
    "{ sizeof(sl_task), offsetof(sl_task, entry_arg), "                    \
    "offsetof(sl_task, is_main), offsetof(sl_task, preempt_disable_depth), " \
    "sizeof(sl_arr), sizeof(sl_map), sizeof(sl_bytes) }"

static void emit_layout_check(CG *cg) {
    emit_line(cg, "    {");
    emit_line(cg, "        extern const size_t sl_rt_layout[%d];", SL_LAYOUT_N);
    emit_line(cg, "        static const size_t sl_ul[%d] = %s;", SL_LAYOUT_N,
              SL_LAYOUT_INIT);
    emit_line(cg, "        if (memcmp(sl_ul, sl_rt_layout, sizeof(sl_ul)) != 0) {");
    emit_line(cg, "            fputs(\"slang: internal error: the program and "
                  "its runtime were compiled with different struct layouts "
                  "(a stale runtime cache, or mismatched build flags)\\n\", "
                  "stderr);");
    emit_line(cg, "            abort();");
    emit_line(cg, "        }");
    emit_line(cg, "    }");
}

/* The memory-mode macro the runtime is compiled under: SL_MEM_VERIFY, under
 * --mem-verify, turns on the allocator's live-block counting (sl_mem.h,
 * sl_rc.c, sl_arena.c). Every translation unit of one program must see the
 * same setting: the single-file prelude, and in a split --dev build both the
 * runtime unit and the common header the user units include. */
static void emit_mem_mode_defines(CG *cg) {
    if (g_mem_verify)
        emit_line(cg, "#define SL_MEM_VERIFY 1");
}

static void compute_struct_cycles(CG *cg);

void emit_prelude(CG *cg) {
    emit_line(cg, "#ifndef _GNU_SOURCE");
    emit_line(cg, "#define _GNU_SOURCE");
    emit_line(cg, "#endif");
    emit_mem_mode_defines(cg);
    /* Whether any type can be in a cycle: the runtime leaves the marks and
       guards out of a program where none can (sl_rc.c). A split build's
       runtime unit serves many programs and keeps them. */
    compute_struct_cycles(cg);
    cg->runtime_untraced = !cg->any_traced;
    emit_line(cg, "#define SL_ANY_TRACED %d", cg->any_traced);
    emit_runtime_file(cg, "sl_mem.h");
    emit_runtime_file(cg, "sl_core.c");
    emit_runtime_file(cg, "sl_rc.c");
    emit_runtime_file(cg, "sl_arena.c");
    emit_runtime_file(cg, "sl_orc.c");
    emit_runtime_file(cg, "sl_tritier_compat.c");
    emit_runtime_file(cg, "sl_ryu_tables.c"); /* float digits, for sl_containers.c */
    emit_runtime_file(cg, "sl_ryu.c");
    emit_runtime_file(cg, "sl_containers.c");
    emit_runtime_file(cg, "sl_sched.c");
    emit_runtime_file(cg, "sl_scc.c"); /* before sl_pool.c, which starts it */
    emit_runtime_file(cg, "sl_pool.c");
    /* The layouts the runtime was compiled with; main() compares its own
       (sl_layout_check below). */
    emit_line(cg, "SL_API const size_t sl_rt_layout[%d] = %s;",
              SL_LAYOUT_N, SL_LAYOUT_INIT);
}


/* Register a raw (not yet canonicalized) function signature. */
void sig_register_raw(CG *cg, Package *p, FuncDecl *f,
                             const char *method_of) {
    if (f->file)
        diag_file = f->file;
    if (is_builtin_name(f->name))
        cg_error(f->line, "cannot redefine builtin '%s'", f->name);
    if (method_of) {
        const char *dot = strrchr(method_of, '.');
        StructDef *sd = struct_find_in_pkg(cg, p->name,
                                           dot ? dot + 1 : method_of);
        if (sd && method_find(cg, sd, f->name, f->line))
            cg_error(f->line, "redefinition of method '%s' on '%s'", f->name,
                     method_of);
    } else if (sig_find_in(cg, p->name, f->name)) {
        cg_error(f->line,
                 "redefinition of function '%s' in package '%s'", f->name,
                 p->name);
    }

    FuncSig sig;
    memset(&sig, 0, sizeof(sig));
    sig.name = f->name;
    sig.pkg = p->name;
    sig.is_pub = f->is_pub;
    sig.is_extern = f->is_extern;
    sig.is_blocking = f->is_blocking;
    if (f->is_blocking)
        cg->want_blocking = 1;
    sig.ret_slang = f->ret_type;
    sig.nparams = f->nparams;
    sig.method_of = method_of;
    sig.lts = f->lts;
    sig.nlts = f->nlts;
    sig.line = f->line;
    sig.file = f->file;
    sig.param_slang =
        (const char **)xmalloc(sizeof(char *) *
                               (f->nparams ? f->nparams : 1));
    for (int m = 0; m < f->nparams; m++)
        sig.param_slang[m] = f->param_types[m];

    if (cg->sigs.count == cg->sigs.cap) {
        cg->sigs.cap = cg->sigs.cap ? cg->sigs.cap * 2 : 8;
        cg->sigs.items = (FuncSig **)xrealloc(
            cg->sigs.items, cg->sigs.cap * sizeof(FuncSig *));
    }
    FuncSig *stored = (FuncSig *)xmalloc(sizeof(FuncSig));
    *stored = sig;
    cg->sigs.items[cg->sigs.count++] = stored;
    cg_lookup_reset(cg);
    f->sig_idx = cg->sigs.count;
}

/* The value of `c:"..."` in a tag, or NULL. */
char *struct_tag_c(const char *tag) {
    for (const char *p = tag; p && *p; p++) {
        if (*p == '"') { /* the value of another key */
            p = strchr(p + 1, '"');
            if (!p)
                return NULL;
            continue;
        }
        if ((p == tag || isspace((unsigned char)p[-1])) &&
            !strncmp(p, "c:\"", 3)) {
            const char *end = strchr(p + 3, '"');
            return end && end > p + 3
                       ? xasprintf("%.*s", (int)(end - p - 3), p + 3)
                       : NULL;
        }
    }
    return NULL;
}

/* Parse Go-style struct field tags (`json:"wire,omitempty"`, `json:"-"`,
 * `json:"-,"`, plus ignored non-json key:"val" pairs) and reject
 * malformed syntax, unknown options, or colliding wire names. */
void parse_struct_field_tags(const char *sname, int line, char **fields,
                             char **ftags, int nfields,
                             char ***json_names_out, int **json_omit_out,
                             int **json_skip_out) {
    if (nfields <= 0) {
        *json_names_out = NULL;
        *json_omit_out = NULL;
        *json_skip_out = NULL;
        return;
    }
    char **jnames = (char **)xmalloc(sizeof(char *) * (size_t)nfields);
    int *jomit = (int *)xmalloc(sizeof(int) * (size_t)nfields);
    int *jskip = (int *)xmalloc(sizeof(int) * (size_t)nfields);
    memset(jomit, 0, sizeof(int) * (size_t)nfields);
    memset(jskip, 0, sizeof(int) * (size_t)nfields);

    for (int i = 0; i < nfields; i++) {
        jnames[i] = fields[i];
        if (!ftags || !ftags[i])
            continue;
        const char *p = ftags[i];
        int saw_json = 0;
        while (*p) {
            while (*p == ' ' || *p == '\t')
                p++;
            if (!*p)
                break;
            if (!isalpha((unsigned char)*p) && *p != '_')
                cg_error(line,
                         "invalid struct tag on field '%s.%s': expected "
                         "key:\"value\" pair (e.g. `json:\"wire_name\"`)",
                         sname, fields[i]);
            const char *kstart = p;
            while (isalnum((unsigned char)*p) || *p == '_' || *p == '-')
                p++;
            size_t klen = (size_t)(p - kstart);
            char *key = (char *)xmalloc(klen + 1);
            memcpy(key, kstart, klen);
            key[klen] = '\0';
            if (*p != ':')
                cg_error(line,
                         "invalid struct tag on field '%s.%s': expected ':' "
                         "after key '%s' (e.g. `%s:\"value\"`)",
                         sname, fields[i], key, key);
            p++;
            if (*p != '"')
                cg_error(line,
                         "invalid struct tag on field '%s.%s': expected '\"' "
                         "after '%s:' (e.g. `%s:\"value\"`)",
                         sname, fields[i], key, key);
            p++;
            char *val = (char *)xmalloc(strlen(p) + 1);
            size_t vlen = 0;
            while (*p && *p != '"') {
                if ((unsigned char)*p < 0x20)
                    cg_error(line,
                             "invalid struct tag on field '%s.%s': control "
                             "character inside tag value",
                             sname, fields[i]);
                if (*p == '\\') {
                    p++;
                    if (!*p)
                        break;
                }
                val[vlen++] = *p++;
            }
            if (*p != '"')
                cg_error(line,
                         "invalid struct tag on field '%s.%s': unterminated "
                         "quoted value in tag '%s'",
                         sname, fields[i], key);
            val[vlen] = '\0';
            p++;
            if (*p && *p != ' ' && *p != '\t')
                cg_error(line,
                         "invalid struct tag on field '%s.%s': expected space "
                         "between tag pairs after '%s:\"...\"'",
                         sname, fields[i], key);

            if (!strcmp(key, "json")) {
                if (saw_json)
                    cg_error(line,
                             "duplicate 'json' tag on field '%s.%s'",
                             sname, fields[i]);
                saw_json = 1;
                if (!strcmp(val, "-")) {
                    jskip[i] = 1;
                    jnames[i] = NULL;
                    jomit[i] = 0;
                } else {
                    const char *comma = strchr(val, ',');
                    size_t nlen = comma ? (size_t)(comma - val) : strlen(val);
                    if (nlen > 0) {
                        for (size_t q = 0; q < nlen; q++) {
                            unsigned char ch = (unsigned char)val[q];
                            if (ch < 0x20 || ch == '"' || ch == '\\')
                                cg_error(line,
                                         "invalid json field name on '%s.%s': "
                                         "contains unsupported character for "
                                         "a JSON key",
                                         sname, fields[i]);
                        }
                        char *wn = (char *)xmalloc(nlen + 1);
                        memcpy(wn, val, nlen);
                        wn[nlen] = '\0';
                        jnames[i] = wn;
                    }
                    if (comma && comma[1] != '\0') {
                        const char *op = comma + 1;
                        for (;;) {
                            const char *next = strchr(op, ',');
                            size_t olen = next ? (size_t)(next - op) : strlen(op);
                            char *opt = (char *)xmalloc(olen + 1);
                            memcpy(opt, op, olen);
                            opt[olen] = '\0';
                            if (olen == 0) {
                                cg_error(line,
                                         "empty json tag option on field "
                                         "'%s.%s' (supported: 'omitempty')",
                                         sname, fields[i]);
                            } else if (!strcmp(opt, "omitempty")) {
                                if (jomit[i])
                                    cg_error(line,
                                             "duplicate 'omitempty' option in "
                                             "json tag on field '%s.%s'",
                                             sname, fields[i]);
                                jomit[i] = 1;
                            } else {
                                cg_error(line,
                                         "unknown json tag option '%s' on "
                                         "field '%s.%s' (supported: "
                                         "'omitempty', or use `json:\"-\"` "
                                         "to skip)",
                                         opt, sname, fields[i]);
                            }
                            free(opt);
                            if (!next)
                                break;
                            op = next + 1;
                        }
                    }
                }
            }
            free(key);
            free(val);
        }
    }

    for (int i = 0; i < nfields; i++) {
        if (jskip[i])
            continue;
        for (int q = 0; q < i; q++) {
            if (!jskip[q] && !strcmp(jnames[q], jnames[i]))
                cg_error(line,
                         "duplicate json field name '%s' in struct '%s' "
                         "(used by fields '%s' and '%s'; rename one with "
                         "`json:\"other\"`)",
                         jnames[i], sname, fields[q], fields[i]);
        }
    }

    *json_names_out = jnames;
    *json_omit_out = jomit;
    *json_skip_out = jskip;
}

/* Collect imports, structs, free functions, and methods from every
 * package, then canonicalize all stored type names. */
/* Tells apart the signatures packages give one C function: calls through
 * each need their own trampoline (extern_part). */
static void number_extern_variants(CG *cg) {
    for (int i = 0; i < cg->sigs.count; i++) {
        FuncSig *a = cg->sigs.items[i];
        if (!a->is_extern)
            continue;
        a->xvariant = 0;
        for (int j = 0; j < i; j++) {
            FuncSig *b = cg->sigs.items[j];
            if (!b->is_extern || b->is_blocking != a->is_blocking ||
                strcmp(a->name, b->name))
                continue;
            int same = a->nparams == b->nparams &&
                       !strcmp(a->ret_slang ? a->ret_slang : "",
                               b->ret_slang ? b->ret_slang : "");
            for (int k = 0; same && k < a->nparams; k++)
                same = !strcmp(a->param_slang[k], b->param_slang[k]);
            if (same) {
                a->xvariant = b->xvariant;
                break;
            }
            if (a->xvariant <= b->xvariant)
                a->xvariant = b->xvariant + 1;
        }
    }
}

void collect_decls(CG *cg, Package *pkgs, int npkgs) {
    int i, j;

    /* imports */
    for (i = 0; i < npkgs; i++) {
        Package *p = &pkgs[i];
        for (j = 0; j < p->prog->nimports; j++) {
            char *ipath = p->prog->import_paths[j];
            char *alias = p->prog->import_aliases && p->prog->import_aliases[j]
                              ? p->prog->import_aliases[j]
                              : path_base(ipath);
            import_push(cg, p->name, alias, pkgs[p->import_pkg[j]].name);
        }
    }

    /* pass 1: free functions + struct shells */
    for (i = 0; i < npkgs; i++) {
        Package *p = &pkgs[i];
        for (j = 0; j < p->prog->nfuncs; j++) {
            FuncDecl *f = p->prog->funcs[j];
            if (f->file)
                diag_file = f->file;
            if (f->ntparams) {
                func_tmpl_register(cg, p, f);
                continue;
            }
            sig_register_raw(cg, p, f, NULL);
        }
        Block *body = p->prog->main_body;
        for (j = 0; j < body->count; j++) {
            Stmt *s = body->stmts[j];
            if (s->file)
                diag_file = s->file;
            if (s->kind != ST_STRUCT)
                continue;
            if (s->as.struct_decl.ntparams) {
                tmpl_register(cg, p->name, s);
                continue;
            }
            if (struct_find_in_pkg(cg, p->name, s->as.struct_decl.name) ||
                tmpl_find_in_pkg(cg, p->name, s->as.struct_decl.name))
                cg_error(s->line,
                         "redefinition of struct '%s' in package '%s'",
                         s->as.struct_decl.name, p->name);
            if (cg->structs.count == cg->structs.cap) {
                cg->structs.cap = cg->structs.cap ? cg->structs.cap * 2 : 8;
                cg->structs.items = (StructDef **)xrealloc(
                    cg->structs.items,
                    cg->structs.cap * sizeof(StructDef *));
            }
            StructDef *sd = (StructDef *)xmalloc(sizeof(StructDef));
            memset(sd, 0, sizeof(*sd));
            cg->structs.items[cg->structs.count++] = sd;
            sd->canonical =
                xasprintf("%s.%s", p->name, s->as.struct_decl.name);
            sd->pkg = p->name;
            sd->name = s->as.struct_decl.name;
            sd->is_pub = s->as.struct_decl.is_pub;
            sd->is_gc = s->as.struct_decl.is_gc;
            sd->is_extern = s->as.struct_decl.is_extern;
            if (sd->is_extern) {
                sd->cname = struct_tag_c(s->as.struct_decl.ctag);
                if (s->as.struct_decl.ctag && !sd->cname)
                    cg_error(s->line, "extern struct '%s': its tag gives its "
                                      "name in C, as in `c:\"struct tm\"`",
                             sd->name);
                if (!sd->cname)
                    sd->cname = sd->name;
            }
            sd->fields = s->as.struct_decl.fields;
            sd->ftypes = (const char **)s->as.struct_decl.ftypes;
            sd->ftags = s->as.struct_decl.ftags;
            sd->nfields = s->as.struct_decl.nfields;
            parse_struct_field_tags(sd->name, s->line, sd->fields, sd->ftags,
                                    sd->nfields, &sd->json_names,
                                    &sd->json_omit, &sd->json_skip);
            sd->lts = s->as.struct_decl.lts;
            sd->nlts = s->as.struct_decl.nlts;
            sd->line = s->line;
            sd->file = s->file;
            cg_lookup_reset(cg);
        }
    }

    /* pass 1b: enum shells. Registered before pass 2 so a struct field
     * of enum type (or an enum's own future needs) can already resolve
     * it via canon_type. */
    collect_enum_decls(cg, pkgs, npkgs);

    /* pass 2: canonicalize struct field types */
    for (i = 0; i < cg->structs.count; i++) {
        StructDef *sd = cg->structs.items[i];
        if (sd->inst)
            continue; /* made, and canonicalized, by generic_canon */
        cg->cur_pkg = sd->pkg;
        if (sd->file)
            diag_file = sd->file;
        for (j = 0; j < sd->nfields; j++) {
            for (int q = 0; q < j; q++) {
                if (!strcmp(sd->fields[q], sd->fields[j]))
                    cg_error(sd->line,
                             "duplicate field '%s' in struct '%s'",
                             sd->fields[j], sd->canonical);
            }
            cg->in_extern_struct = sd->is_extern;
            sd->ftypes[j] = canon_type(cg, sd->ftypes[j], sd->line);
            cg->in_extern_struct = 0;
            if (sd->is_extern)
                check_extern_field(cg, sd, j);
            check_declared_lts(sd->lts, sd->nlts, sd->ftypes[j], sd->line);
        }
    }

    canon_enum_payloads(cg);

    /* pass 3: methods from impl blocks */
    for (i = 0; i < npkgs; i++) {
        Package *p = &pkgs[i];
        Block *body = p->prog->main_body;
        for (j = 0; j < body->count; j++) {
            Stmt *s = body->stmts[j];
            if (s->file)
                diag_file = s->file;
            if (s->kind != ST_IMPL)
                continue;
            StructDef *sd =
                struct_find_in_pkg(cg, p->name, s->as.impl.struct_name);
            if (sd && s->as.impl.ntparams)
                cg_error(s->line,
                         "'%s' is not generic; this impl block declares %d "
                         "type parameter%s",
                         s->as.impl.struct_name, s->as.impl.ntparams,
                         s->as.impl.ntparams == 1 ? "" : "s");
            if (!sd && tmpl_find_in_pkg(cg, p->name, s->as.impl.struct_name)) {
                tmpl_register_impl(cg, p, s);
                continue;
            }
            if (!sd)
                cg_error(s->line, "impl of unknown struct '%s'",
                         s->as.impl.struct_name);
            for (int q = 0; q < s->as.impl.nfuncs; q++)
                sig_register_raw(cg, p, s->as.impl.funcs[q],
                                 sd->canonical);
        }
    }

    /* Two declarations must never share a C symbol. mangle_sig keeps
     * methods apart from functions, but slang identifiers may contain
     * "__", so `fn Point__m_x` could still spell a method's symbol. Caught
     * here, by name, rather than as a duplicate definition in the C. */
    {
        char **syms = (char **)xmalloc(sizeof(char *) *
                                       (cg->sigs.count ? cg->sigs.count : 1));
        for (i = 0; i < cg->sigs.count; i++) {
            FuncSig *a = cg->sigs.items[i];
            syms[i] = mangle_sig(a);
            if (a->file)
                diag_file = a->file;
            if (a->is_extern)
                continue;
            for (j = 0; j < i; j++) {
                FuncSig *b = cg->sigs.items[j];
                if (!b->is_extern && !strcmp(syms[i], syms[j]))
                    cg_error(a->line,
                             "'%s' and '%s' (line %d) would be the same C "
                             "function %s; rename one",
                             a->name, b->name, b->line, syms[i]);
            }
        }
    }

    /* pass 4: canonicalize all signatures */
    for (i = 0; i < cg->sigs.count; i++) {
        FuncSig *sig = cg->sigs.items[i];
        cg->cur_pkg = sig->pkg;
        if (sig->file)
            diag_file = sig->file;
        for (j = 0; j < sig->nparams; j++) {
            ((char **)sig->param_slang)[j] =
                (char *)canon_type(cg, sig->param_slang[j], sig->line);
            check_declared_lts(sig->lts, sig->nlts, sig->param_slang[j],
                              sig->line);
            if (sig->is_extern)
                check_extern_type(cg, sig->param_slang[j], sig->line,
                                  "parameter");
        }
        if (sig->ret_slang) {
            sig->ret_slang = canon_type(cg, sig->ret_slang, sig->line);
            check_declared_lts(sig->lts, sig->nlts, sig->ret_slang, sig->line);
        }
        if (sig->is_extern && sig->ret_slang)
            check_extern_ret_type(cg, sig->ret_slang, sig->line);
    }
    number_extern_variants(cg);
    collect_exports(cg, pkgs, npkgs);
    check_includes(cg, pkgs, npkgs);
    /* After the imports are known, before any body is checked: a guard
     * whose else ends in die(..) must already know die never returns. */
    compute_noreturn(cg, pkgs, npkgs);
    compute_leaf_fns(cg, pkgs, npkgs);
    compute_quiet_fns(cg, pkgs, npkgs);
    cg->decls_done = 1;
}

/* Type of a constant-literal initializer, or error. */
const char *literal_type(CG *cg, Expr *e, int line) {
    (void)cg;
    switch (e->kind) {
    /* past the largest int, a literal is a u64 (infer_type) */
    case EX_INT:    return e->as.int_lit.big_u64 ? "u64" : "int";
    case EX_FLOAT:  return "float";
    case EX_STRING: return "str";
    case EX_BYTES:  return "bytes";
    case EX_BOOL:   return "bool";
    case EX_UNARY:
        if (!strcmp(e->as.unary.op, "-")) {
            Expr *o = e->as.unary.operand;
            if (o->kind == EX_INT)
                return o->as.int_lit.big_u64 ? "u64" : "int";
            if (o->kind == EX_FLOAT) return "float";
        }
        break;
    default:
        break;
    }
    cg_error(line,
             "package-level variables must be initialized with constant "
             "literals");
    return NULL; /* unreachable */
}

/* C source text for a constant-literal initializer. */
char *gen_const_init(Expr *e) {
    switch (e->kind) {
    case EX_INT:
        if (e->as.int_lit.big_u64)
            return xasprintf("%lluULL",
                             (unsigned long long)e->as.int_lit.value);
        return xasprintf("%lld", e->as.int_lit.value);
    case EX_FLOAT:
        return gen_float_literal(e->as.float_lit.value);
    case EX_STRING:
        return c_string_literal(e->as.str_lit.value);
    case EX_BOOL:
        return xstrdup(e->as.bool_lit.value ? "true" : "false");
    case EX_UNARY: {
        char *o = gen_const_init(e->as.unary.operand);
        return xasprintf("(-%s)", o);
    }
    default:
        return NULL; /* unreachable: validated by literal_type */
    }
}

/* Emit package-level variables of all imported packages as C globals
 * and register them in the symbol table. */
void emit_globals(CG *cg, Package *pkgs, int npkgs, int main_index) {
    int any = 0;
    for (int i = 0; i < npkgs; i++) {
        if (i == main_index && !codegen_lib())
            continue; /* main pkg top-level lets are locals of main() */
        Package *p = &pkgs[i];
        Block *body = p->prog->main_body;
        for (int j = 0; j < body->count; j++) {
            Stmt *s = body->stmts[j];
            if (s->kind == ST_STRUCT || s->kind == ST_ENUM || s->kind == ST_IMPL)
                continue; /* handled by collect_decls */
            if (s->file)
                diag_file = s->file;
            if (s->kind != ST_LET && i == main_index)
                cg_error(s->line, "a library has no top-level statements, only "
                                  "'let' constants: nothing runs until C calls "
                                  "one of its functions");
            if (s->kind != ST_LET)
                cg_error(s->line,
                         "only 'let' declarations are allowed at top "
                         "level in an imported package");
            const char *t = literal_type(cg, s->as.let.init, s->line);
            if (is_arr(t))
                cg_error(s->line,
                         "package-level lists are not supported yet");
            if (s->as.let.type_ann) {
                /* As for a let in a function, the type written is the
                   constant's, and the literal must fit it. A box (`gc int`)
                   takes the value too, but is not a constant. */
                const char *pkg = cg->cur_pkg;
                char *inner;
                cg->cur_pkg = p->name;
                const char *ann = canon_type(cg, s->as.let.type_ann, s->line);
                cg->cur_pkg = pkg;
                if (type_wrap(ann, &inner) != TW_NONE ||
                    !value_assignable(ann, s->as.let.init, t))
                    cg_error(s->line,
                             "cannot initialize %s '%s' with a value of type "
                             "%s", ann, s->as.let.name, t);
                t = ann;
            }
            if (glob_find(cg, p->name, s->as.let.name))
                cg_error(s->line, "duplicate variable '%s' in package '%s'",
                         s->as.let.name, p->name);
            glob_push(cg, s->as.let.name, p->name, t, s->as.let.is_pub);
            const char *vis = cg->split_emit_mode == 3 ? "" : "static ";
            if (is_bytes(t)) {
                Expr *init = s->as.let.init;
                char *m = mangle_glob(p->name, s->as.let.name);
                if (cg->split_emit_mode == 3) {
                    StrBuf *prev = cg_use_hdr(cg);
                    emit_line(cg, "extern sl_bytes *const %s;", m);
                    cg->out = prev;
                }
                /* Every use takes a bytes as `sl_bytes *`, so the global is
                   a constant pointer to a static header, like
                   sl_bytes_empty: not an RC block (a release skips it), and
                   sound to share because nothing changes a bytes' length
                   or pointer after it is built. The data is writable --
                   `G[0] = 65`, or a function handed G that writes to it,
                   changes the one package-wide value, as for any bytes
                   held in two places; the global itself cannot be
                   reassigned. */
                emit_line(cg, "static unsigned char %s_bdata[] = %s;",
                          m, c_bytes_literal(init->as.bytes_lit.data,
                                             init->as.bytes_lit.len));
                /* Under RC every use retains/releases the bytes, which
                   touches the 8-byte sl_hdr just before the object. Lay
                   the object out like an sl_rc_prefix allocation, with
                   SL_HDR_ARENA set so retain/release/share are no-ops:
                   the value is immortal, exactly as before. The fields
                   spell out sl_hdr (rc, type_id = SL_TID_BYTES, flags =
                   SL_HDR_ARENA, color) so this does not need sl_mem.h,
                   which a dev build without tritier leaves out. */
                emit_line(cg, "static _Alignas(16) struct { uint64_t pre; "
                              "uint32_t rc; uint16_t tid; uint8_t flags; "
                              "uint8_t color; sl_bytes obj; } %s_obj = "
                              "{ 0, 1, 3, 4, 0, { %lld, %s_bdata } };",
                          m, init->as.bytes_lit.len, m);
                emit_line(cg, "%ssl_bytes *const %s = &%s_obj.obj;",
                          vis, m, m);
            } else {
                const char *mt = map_type(t);
                char *m = mangle_glob(p->name, s->as.let.name);
                if (cg->split_emit_mode == 3) {
                    StrBuf *prev = cg_use_hdr(cg);
                    emit_line(cg, "extern %s %s;", mt, m);
                    cg->out = prev;
                }
                emit_line(cg, "%s%s %s = %s;", vis, mt, m,
                          gen_const_init(s->as.let.init));
            }
            any = 1;
        }
    }
    if (any)
        emit_line(cg, "");
}

/* Emit forward declarations and definitions for every struct. */
/* Split from the bodies below so fn typedefs can sit BETWEEN them.
 * The dependency is genuinely circular -- a struct field may hold a
 * function value, and a function type may take a struct -- so one of
 * the two has to be satisfied by an incomplete type. A forward-declared
 * struct is legal in a function-pointer typedef's parameter list (it
 * only has to be complete where the pointer is CALLED, by which point
 * the bodies below have been emitted); the reverse is not, because a
 * struct field needs its member's size. */
void emit_struct_fwd_decls(CG *cg) {
    if (!cg->structs.count)
        return;
    for (int i = 0; i < cg->structs.count; i++) {
        char *m = mangle_struct(cg->structs.items[i]->canonical);
        emit_line(cg, "typedef struct %s %s;", m, m);
    }
    emit_line(cg, "");
}

/* A struct's body needs each by-value field's struct complete before it,
 * so bodies go out dependencies first. Declaration order is kept wherever
 * it already works (a struct is emitted at its own position unless a
 * by-value field's struct has not been yet), which is what makes the
 * output for programs without this problem unchanged. A generic instance is
 * the case that needs it: `Pair[Point,Point]` is entered in the table
 * after every declared struct, but a struct declared BEFORE the use can
 * hold it by value. */
static void emit_struct_body(CG *cg, StructDef *sd, unsigned char *state);
static void emit_value_body(CG *cg, const char *cname, int has_roots, int n,
                            const char *const *ctypes, const char *const *names);

/* Whether a result instantiation holds v/e by value, so its body needs
 * their types complete. Every result is held by value now (see
 * type_is_gc_ptr). */
static int res_inst_is_value(CG *cg, ResInst *r);

/* Find the registered instantiation for canonical type `t`
 * ("result[T,E]"), or NULL if `t` is not a result type or was never
 * registered (field/decoder types always are: canonicalization
 * registers them on first sight). */
static ResInst *res_find(CG *cg, const char *t) {
    char *tv, *te;
    if (!is_result(t))
        return NULL;
    result_te(t, &tv, &te);
    for (int i = 0; i < cg->res.count; i++) {
        if (!strcmp(cg->res.items[i].tv, tv) &&
            !strcmp(cg->res.items[i].te, te))
            return &cg->res.items[i];
    }
    return NULL;
}

/* Emit the body of a VALUE-type result instantiation (v/e are held by
 * value, so the body needs their types complete). Dependencies first: a payload that is itself a
 * value-type result is emitted recursively; a plain-struct payload
 * pulls its struct body through the same state array the struct
 * phase uses, so cross-kind cycles are caught, not infinitely
 * recursed. Anything else (scalars, pointers, containers) needs
 * nothing. Re-entry while in progress is a by-value cycle --
 * result[S, E] where S (transitively) holds the same result --
 * which would need an infinitely large value: a compile error with
 * a fix, mirroring emit_struct_body's own self-containment error. */
static void emit_res_value_body(CG *cg, ResInst *r, unsigned char *sstate,
                                int line);

static OptInst *opt_find(CG *cg, const char *t) {
    if (!is_opt(t))
        return NULL;
    char *inner = opt_inner(t);
    for (int i = 0; i < cg->opts.count; i++)
        if (!strcmp(cg->opts.items[i].inner, inner))
            return &cg->opts.items[i];
    return NULL;
}

static void emit_opt_value_body(CG *cg, OptInst *o, unsigned char *sstate,
                                int line);

/* The struct a fixed array is in C (is_fixed), once, after its element. */
static void emit_fixed_body(CG *cg, const char *t, unsigned char *sstate) {
    int i = 0;
    while (i < cg->nfixed && strcmp(cg->fixed[i], t))
        i++;
    if (i == cg->nfixed || cg->fixed_done[i])
        return;
    long long n;
    char *el = fixed_parts(t, &n);
    if (is_fixed(el))
        emit_fixed_body(cg, el, sstate);
    StructDef *dep = struct_find_canon(cg, el);
    if (dep) {
        int di = 0;
        while (cg->structs.items[di] != dep)
            di++;
        if (sstate[di] == 1)
            cg_error(dep->line,
                     "extern struct '%s' contains itself by value through a "
                     "fixed array; hold a ptr[%s]",
                     dep->name, dep->name);
        emit_struct_body(cg, dep, sstate);
    }
    cg->fixed_done[i] = 1;
    emit_line(cg, "typedef struct { %s a[%lld]; } %s;", ctype_of(cg, el), n,
              ctype_of(cg, t));
}

static void emit_struct_body(CG *cg, StructDef *sd, unsigned char *state) {
    int self = -1;
    for (int i = 0; i < cg->structs.count; i++) {
        if (cg->structs.items[i] == sd)
            self = i;
    }
    if (state[self] == 2)
        return;
    if (state[self] == 1)
        /* Re-entered while in progress. A direct struct-through-
         * struct loop never gets here (the field loop below errors
         * first), so the path back runs through a result body: the
         * struct holds a result that (transitively) holds it back,
         * all by value -- infinitely large by construction. */
        cg_error(sd->line,
                 "cannot lay out struct '%s': it contains itself by value "
                 "through an opt or result payload, which would need an "
                 "infinitely large value; make it (or the type that holds "
                 "it back) a gc struct",
                 sd->canonical);
    state[self] = 1; /* in progress */
    for (int j = 0; j < sd->nfields; j++) {
        StructDef *dep = struct_find_canon(cg, sd->ftypes[j]);
        if (dep && !dep->is_gc) {
            int di = -1;
            for (int i = 0; i < cg->structs.count; i++) {
                if (cg->structs.items[i] == dep)
                    di = i;
            }
            if (state[di] == 1)
                cg_error(sd->line,
                         "struct '%s' contains itself by value through field "
                         "'%s'; hold %s",
                         sd->canonical, sd->fields[j],
                         sd->is_extern ? "a ptr[...] to it, as C does"
                                       : "it in an opt[...], or make it a gc "
                                         "struct");
            emit_struct_body(cg, dep, state);
            continue;
        }
        /* A field of value-result type is held by value too (see
         * ctype_of), so its body must precede this struct's -- the
         * mirror image of a result holding a plain struct. Anything
         * else is not a type that can appear here by value. */
        if (is_fixed(sd->ftypes[j]))
            emit_fixed_body(cg, sd->ftypes[j], state);
        else if (!dep) {
            EnumDef *ed = enum_find_canon(cg, sd->ftypes[j]);
            if (ed && ed->has_payload) {
                emit_enum_body(cg, ed, state, sd->line);
                continue;
            }
            ResInst *ri = res_find(cg, sd->ftypes[j]);
            if (ri && res_inst_is_value(cg, ri))
                emit_res_value_body(cg, ri, state, sd->line);
            OptInst *oi = opt_find(cg, sd->ftypes[j]);
            if (oi)
                emit_opt_value_body(cg, oi, state, sd->line);
        }
    }
    char *m = mangle_struct(sd->canonical);
    /* A gc struct is held through a pointer, never copied into a slot
     * whole, so only a value struct needs its padding named
     * (emit_value_body). */
    int roots = 0;
    const char **ctypes = (const char **)xmalloc(sizeof(char *) * (size_t)(sd->nfields ? sd->nfields : 1));
    const char **names = (const char **)xmalloc(sizeof(char *) * (size_t)(sd->nfields ? sd->nfields : 1));
    for (int j = 0; j < sd->nfields; j++) {
        ctypes[j] = ctype_of(cg, sd->ftypes[j]);
        names[j] = sanitize_ident(sd->fields[j]);
        if (type_has_gc_roots(cg, sd->ftypes[j]))
            roots = 1;
    }
    emit_value_body(cg, m, roots && !sd->is_gc && sd->nfields > 0, sd->nfields,
                    ctypes, names);
    state[self] = 2;
}

/* Struct bodies and value-type result bodies share one dependency
 * ordering because each can hold the other by value: a struct field
 * of result[PlainT, E] type needs that result's body complete, and a
 * result[PlainT, E] body needs PlainT's body complete. Pointer-held
 * members (gc structs, containers, opts, pointer-type results) need
 * only the forward declarations, never ordering. Bodies pull their
 * dependencies recursively through the two state markings (struct
 * `state`, result `body_state`), so a genuine by-value cycle --
 * infinitely large by construction -- is a compile error naming the
 * loop, not a silent miscompile or a stack overflow in the
 * compiler. Anything no struct pulled in (a value-result no field
 * needs) is swept at the end, so every instantiation still gets
 * exactly one body. */
void emit_struct_and_value_res_types(CG *cg) {
    /* Emission runs more than once per CG (a dry run precedes the real
     * one, sharing every table): body_state must start fresh each
     * time, exactly like the struct `state` array below, or the real
     * run would see the dry run's marks and emit nothing. */
    for (int i = 0; i < cg->res.count; i++)
        cg->res.items[i].body_state =
            (cg->split_emit_mode >= 2 && cg->res.items[i].is_native) ? 2 : 0;
    for (int i = 0; i < cg->opts.count; i++)
        cg->opts.items[i].body_state =
            (cg->split_emit_mode >= 2 && cg->opts.items[i].is_native) ? 2 : 0;
    for (int i = 0; i < cg->enums.count; i++)
        cg->enums.items[i].body_state = 0;
    free(cg->fixed_done);
    cg->fixed_done = (unsigned char *)xmalloc((size_t)cg->nfixed + 1);
    memset(cg->fixed_done, 0, (size_t)cg->nfixed + 1);
    unsigned char *sstate = NULL;
    if (cg->structs.count) {
        sstate = (unsigned char *)xmalloc((size_t)cg->structs.count);
        memset(sstate, 0, (size_t)cg->structs.count);
        for (int i = 0; i < cg->structs.count; i++)
            emit_struct_body(cg, cg->structs.items[i], sstate);
    }
    for (int i = 0; i < cg->res.count; i++) {
        ResInst *r = &cg->res.items[i];
        if (res_inst_is_value(cg, r) && r->body_state != 2)
            emit_res_value_body(cg, r, sstate, 0);
    }
    for (int i = 0; i < cg->opts.count; i++)
        if (cg->opts.items[i].body_state != 2)
            emit_opt_value_body(cg, &cg->opts.items[i], sstate, 0);
    for (int i = 0; i < cg->enums.count; i++) {
        EnumDef *ed = &cg->enums.items[i];
        if (ed->has_payload && ed->body_state != 2)
            emit_enum_body(cg, ed, sstate, ed->line);
    }
    free(sstate);
}

/* ---- Tri-Tier Type Table, Drop/Share/Visit Codegen & Static Acyclicity ---- */

static int struct_index_of(CG *cg, const char *canon) {
    for (int i = 0; i < cg->structs.count; i++) {
        if (!strcmp(cg->structs.items[i]->canonical, canon))
            return i;
    }
    return -1;
}

/* What a walk over the types a type holds references to is looking for:
 * the struct at index `idx` (-1 for none), or a list or map with slots of
 * type `elem` (NULL for none). Each struct and enum is entered once: an
 * enum can hold itself through a list (enum J { List([J]) }), and a walk
 * that did not remember it never ended. With `sync` the walk goes on
 * through channels and joins. The per-task collector cannot follow those
 * (both are shared from the start); the collector of shared cycles does. */
typedef struct {
    int idx;
    int enum_idx; /* the enum looked for, or -1 */
    const char *elem;
    int sync;
    uint8_t *structs_seen, *enums_seen;
} TypeReach;

static int type_reaches(CG *cg, const char *t, TypeReach *r);

static int struct_fields_reach(CG *cg, StructDef *sd, TypeReach *r) {
    for (int i = 0; i < sd->nfields; i++) {
        if (type_reaches(cg, sd->ftypes[i], r))
            return 1;
    }
    return 0;
}

static int type_reaches(CG *cg, const char *t, TypeReach *r) {
    if (!t || !t[0]) return 0;
    if (is_opt(t))
        return type_reaches(cg, opt_inner(t), r);
    if (is_result(t)) {
        char *tv, *te;
        result_te(t, &tv, &te);
        return type_reaches(cg, tv, r) || type_reaches(cg, te, r);
    }
    if (is_arr(t)) {
        const char *e = arr_elem(t);
        return (r->elem && !strcmp(e, r->elem)) || type_reaches(cg, e, r);
    }
    if (is_chan(t) || is_join(t)) {
        if (!r->sync) return 0;
        const char *e = is_chan(t) ? chan_elem(t) : join_elem(t);
        return (r->elem && !strcmp(e, r->elem)) || type_reaches(cg, e, r);
    }
    if (is_map(t)) {
        char *tk, *tv;
        map_kv(t, &tk, &tv);
        if (r->elem && (!strcmp(tk, r->elem) || !strcmp(tv, r->elem)))
            return 1;
        return type_reaches(cg, tk, r) || type_reaches(cg, tv, r);
    }
    if (is_tagged_enum(cg, t)) {
        EnumDef *ed = enum_find_canon(cg, t);
        if (!ed) return 0;
        int ei = (int)(ed - cg->enums.items);
        if (ei == r->enum_idx) return 1;
        if (r->enums_seen[ei]) return 0;
        r->enums_seen[ei] = 1;
        for (int v = 0; v < ed->nvariants; v++) {
            for (int f = 0; f < ed->v_ntypes[v]; f++) {
                if (type_reaches(cg, ed->v_types[v][f], r))
                    return 1;
            }
        }
        return 0;
    }
    int idx = struct_index_of(cg, t);
    if (idx < 0) return 0;
    if (idx == r->idx) return 1;
    if (r->structs_seen[idx]) return 0;
    r->structs_seen[idx] = 1;
    return struct_fields_reach(cg, cg->structs.items[idx], r);
}

static void type_reach_reset(CG *cg, TypeReach *r) {
    memset(r->structs_seen, 0, (size_t)cg->structs.count + 1);
    memset(r->enums_seen, 0, (size_t)cg->enums.count + 1);
}

static void type_reach_init(CG *cg, TypeReach *r) {
    r->idx = r->enum_idx = -1;
    r->elem = NULL;
    r->sync = 0;
    r->structs_seen = (uint8_t *)xmalloc((size_t)cg->structs.count + 1);
    r->enums_seen = (uint8_t *)xmalloc((size_t)cg->enums.count + 1);
    type_reach_reset(cg, r);
}

static void type_reach_free(TypeReach *r) {
    free(r->structs_seen);
    free(r->enums_seen);
}

/* The header flags for a container (a list, map, channel or join) with
 * slots of type `t`: whether it can be part of a reference cycle, that is,
 * whether a value of type t leads back to a container of t. SL_HDR_CYCLIC as
 * for a struct of a cyclic type, SL_HDR_TRACED when channels and joins are
 * followed too. */
unsigned elem_reaches_own_container(CG *cg, const char *t) {
    TypeReach r;
    unsigned flags = 0;
    type_reach_init(cg, &r);
    r.elem = t;
    if (type_reaches(cg, t, &r))
        flags = CG_HDR_CYCLIC | CG_HDR_TRACED;
    if (!flags) {
        type_reach_reset(cg, &r);
        r.sync = 1;
        if (type_reaches(cg, t, &r))
            flags = CG_HDR_TRACED;
    }
    type_reach_free(&r);
    return flags;
}

unsigned struct_hdr_flags(StructDef *sd) {
    return (sd->is_cyclic ? CG_HDR_CYCLIC : 0u) |
           (sd->is_traced ? CG_HDR_TRACED : 0u);
}

static void compute_struct_cycles(CG *cg) {
    int n = cg->structs.count;
    TypeReach r;
    type_reach_init(cg, &r);
    for (int i = 0; i < n; i++) {
        StructDef *sd = cg->structs.items[i];
        sd->type_id = 7 + i; /* SL_TID_USER_BASE + i */
        sd->is_cyclic = sd->is_traced = 0;
        if (!sd->is_gc) continue;
        r.idx = i;
        r.sync = 0;
        type_reach_reset(cg, &r);
        if (struct_fields_reach(cg, sd, &r))
            sd->is_cyclic = sd->is_traced = 1;
        if (sd->is_cyclic) continue;
        r.sync = 1;
        type_reach_reset(cg, &r);
        if (struct_fields_reach(cg, sd, &r))
            sd->is_traced = 1;
    }
    /* Does any type lead back to itself at all, a value struct or an enum
       through a list or a channel included? A program where none does needs
       no guard on any store (rc_slot_store). */
    cg->any_traced = 0;
    r.sync = 1;
    for (int i = 0; i < n && !cg->any_traced; i++) {
        type_reach_reset(cg, &r);
        r.idx = i;
        cg->any_traced = cg->structs.items[i]->is_traced ||
                         struct_fields_reach(cg, cg->structs.items[i], &r);
    }
    r.idx = -1;
    for (int i = 0; i < cg->enums.count && !cg->any_traced; i++) {
        EnumDef *ed = &cg->enums.items[i];
        r.enum_idx = i;
        type_reach_reset(cg, &r);
        for (int v = 0; v < ed->nvariants; v++)
            for (int f = 0; f < ed->v_ntypes[v]; f++)
                cg->any_traced |= type_reaches(cg, ed->v_types[v][f], &r);
    }
    type_reach_free(&r);
}

static int type_has_rc_fields(CG *cg, const char *t);

int struct_has_rc_fields(CG *cg, StructDef *sd) {
    for (int i = 0; i < sd->nfields; i++) {
        if (type_has_rc_fields(cg, sd->ftypes[i]))
            return 1;
    }
    return 0;
}

static int type_has_rc_fields(CG *cg, const char *t) {
    if (!t || !t[0]) return 0;
    if (is_arr(t) || is_map(t) || !strcmp(t, "bytes") || !strcmp(t, "str")) return 1;
    if (is_chan(t) || is_mutex(t) || is_join(t)) return 1;
    if (!strncmp(t, "gc ", 3)) return 1; /* a `gc T` box (type_is_rc_managed) */
    StructDef *sd = struct_find_canon(cg, t);
    if (sd) {
        if (sd->is_gc) return 1;
        return struct_has_rc_fields(cg, sd);
    }
    if (is_opt(t)) return type_has_rc_fields(cg, opt_inner(t));
    if (is_result(t)) {
        char *tv, *te;
        result_te(t, &tv, &te);
        return type_has_rc_fields(cg, tv) || type_has_rc_fields(cg, te);
    }
    if (is_tagged_enum(cg, t)) {
        EnumDef *ed = enum_find_canon(cg, t);
        if (!ed) return 0;
        for (int v = 0; v < ed->nvariants; v++)
            for (int f = 0; f < ed->v_ntypes[v]; f++)
                if (type_has_rc_fields(cg, ed->v_types[v][f]))
                    return 1;
    }
    return 0;
}

int type_is_rc_value(CG *cg, const char *t) {
    if (!t || !t[0] || type_is_rc_managed(cg, t))
        return 0;
    StructDef *sd = struct_find_canon(cg, t);
    if (sd && !sd->is_gc)
        return struct_has_rc_fields(cg, sd);
    if (is_opt(t))
        return type_has_rc_fields(cg, opt_inner(t));
    if (is_result(t)) {
        char *tv, *te;
        result_te(t, &tv, &te);
        return type_has_rc_fields(cg, tv) || type_has_rc_fields(cg, te);
    }
    /* A tagged enum is a tag and a union of payloads, held by value: an
       RC value when a payload holds a reference. Left out, an enum local,
       list element or return never took or dropped its payload's
       references (tests/tagged_enums leaked 2000 blocks). */
    if (is_tagged_enum(cg, t))
        return type_has_rc_fields(cg, t);
    return 0;
}

void emit_rc_val_op(CG *cg, const char *expr, const char *t, int mode) {
    if (!t || !t[0]) return;
    if (is_tagged_enum(cg, t)) {
        char *op = rc_val_op_str(cg, expr, t, mode);
        if (op[0])
            emit_line(cg, "%s", op);
        return;
    }
    if (type_is_rc_managed(cg, t)) {
        if (mode == 0)
            emit_line(cg, "%s((void *)(%s));", rc_release_fn(t), expr);
        else if (mode == 1)
            emit_line(cg, "%s((void *)(%s));", rc_share_fn(t), expr);
        else if (mode == 3)
            emit_line(cg, "%s((void *)(%s));", rc_retain_fn(t), expr);
        return;
    }
    StructDef *sd = struct_find_canon(cg, t);
    if (sd && !sd->is_gc && struct_has_rc_fields(cg, sd)) {
        char *m = mangle_struct(sd->canonical);
        if (mode == 0)
            emit_line(cg, "sl_drop_%s((void *)&(%s));", m, expr);
        else if (mode == 1)
            emit_line(cg, "sl_share_%s((void *)&(%s));", m, expr);
        else if (mode == 3)
            emit_line(cg, "sl_retain_val_%s((void *)&(%s));", m, expr);
        return;
    }
    if (is_opt(t)) {
        const char *in = opt_inner(t);
        if (!type_has_rc_fields(cg, in)) return;
        emit_line(cg, "if ((%s).has) {", expr);
        cg->indent++;
        emit_rc_val_op(cg, xasprintf("(%s).v", expr), in, mode);
        cg->indent--;
        emit_line(cg, "}");
        return;
    }
    if (is_result(t)) {
        char *tv, *te;
        result_te(t, &tv, &te);
        int hv = type_has_rc_fields(cg, tv);
        int he = type_has_rc_fields(cg, te);
        if (hv && he) {
            emit_line(cg, "if ((%s).ok) {", expr);
            cg->indent++;
            emit_rc_val_op(cg, xasprintf("(%s).v", expr), tv, mode);
            cg->indent--;
            emit_line(cg, "} else {");
            cg->indent++;
            emit_rc_val_op(cg, xasprintf("(%s).e", expr), te, mode);
            cg->indent--;
            emit_line(cg, "}");
        } else if (hv) {
            emit_line(cg, "if ((%s).ok) {", expr);
            cg->indent++;
            emit_rc_val_op(cg, xasprintf("(%s).v", expr), tv, mode);
            cg->indent--;
            emit_line(cg, "}");
        } else if (he) {
            emit_line(cg, "if (!(%s).ok) {", expr);
            cg->indent++;
            emit_rc_val_op(cg, xasprintf("(%s).e", expr), te, mode);
            cg->indent--;
            emit_line(cg, "}");
        }
    }
}

char *rc_val_op_str(CG *cg, const char *expr, const char *t, int mode) {
    if (!t || !t[0]) return xstrdup("");
    if (type_is_rc_managed(cg, t)) {
        if (mode == 0)
            return xasprintf("%s((void *)(%s)); ", rc_release_fn(t), expr);
        if (mode == 1)
            return xasprintf("%s((void *)(%s)); ", rc_share_fn(t), expr);
        if (mode == 3)
            return xasprintf("%s((void *)(%s)); ", rc_retain_fn(t), expr);
        /* mode 2: an ORC visit, with `cb` and `ctx` in scope. A str is a
           leaf (and may be a literal, which has no header). */
        if (mode == 2 && strcmp(t, "str") != 0)
            return xasprintf("if (%s) cb((void *)(%s), ctx); ", expr, expr);
        return xstrdup("");
    }
    StructDef *sd = struct_find_canon(cg, t);
    if (sd && !sd->is_gc && struct_has_rc_fields(cg, sd) && mode == 2) {
        StrBuf v;
        sb_init(&v);
        sb_append(&v, "");
        for (int i = 0; i < sd->nfields; i++)
            sb_append(&v, rc_val_op_str(cg,
                                        xasprintf("(%s).%s", expr,
                                                  sanitize_ident(sd->fields[i])),
                                        sd->ftypes[i], 2));
        return v.data;
    }
    if (sd && !sd->is_gc && struct_has_rc_fields(cg, sd)) {
        char *m = mangle_struct(sd->canonical);
        if (mode == 0)
            return xasprintf("sl_drop_%s((void *)&(%s)); ", m, expr);
        if (mode == 1)
            return xasprintf("sl_share_%s((void *)&(%s)); ", m, expr);
        if (mode == 3)
            return xasprintf("sl_retain_val_%s((void *)&(%s)); ", m, expr);
        return xstrdup("");
    }
    if (is_opt(t)) {
        const char *in = opt_inner(t);
        if (!type_has_rc_fields(cg, in)) return xstrdup("");
        char *sub = rc_val_op_str(cg, xasprintf("(%s).v", expr), in, mode);
        return xasprintf("if ((%s).has) { %s} ", expr, sub);
    }
    if (is_result(t)) {
        char *tv, *te;
        result_te(t, &tv, &te);
        int hv = type_has_rc_fields(cg, tv);
        int he = type_has_rc_fields(cg, te);
        if (hv && he) {
            char *sv = rc_val_op_str(cg, xasprintf("(%s).v", expr), tv, mode);
            char *se = rc_val_op_str(cg, xasprintf("(%s).e", expr), te, mode);
            return xasprintf("if ((%s).ok) { %s} else { %s} ", expr, sv, se);
        } else if (hv) {
            char *sv = rc_val_op_str(cg, xasprintf("(%s).v", expr), tv, mode);
            return xasprintf("if ((%s).ok) { %s} ", expr, sv);
        } else if (he) {
            char *se = rc_val_op_str(cg, xasprintf("(%s).e", expr), te, mode);
            return xasprintf("if (!(%s).ok) { %s} ", expr, se);
        }
    }
    if (is_tagged_enum(cg, t)) {
        EnumDef *ed = enum_find_canon(cg, t);
        if (!ed)
            return xstrdup("");
        StrBuf sb;
        sb_init(&sb);
        sb_append(&sb, "");
        int any_case = 0;
        for (int v = 0; v < ed->nvariants; v++) {
            StrBuf ops;
            sb_init(&ops);
            sb_append(&ops, "");
            for (int f = 0; f < ed->v_ntypes[v]; f++)
                sb_append(&ops, rc_val_op_str(
                                    cg, xasprintf("(%s).u.v%d._%d", expr, v, f),
                                    ed->v_types[v][f], mode));
            if (!ops.data[0])
                continue;
            if (!any_case)
                sb_append(&sb, xasprintf("switch ((%s).tag) { ", expr));
            any_case = 1;
            sb_append(&sb, xasprintf("case %d: { %sbreak; } ",
                                     (int)ed->values[v], ops.data));
        }
        if (any_case)
            sb_append(&sb, "default: break; } ");
        return sb.data;
    }
    return xstrdup("");
}

static void emit_rc_value_op(CG *cg, const char *path, const char *t, int mode) {
    if (type_is_rc_managed(cg, t)) {
        if (mode == 0) {
            emit_line(cg, "if (o->%s) { %s((void *)o->%s); o->%s = NULL; }",
                      path, rc_release_fn(t), path, path);
        } else if (mode == 1) {
            emit_line(cg, "%s((void *)o->%s);", rc_share_fn(t), path);
        } else if (mode == 3) {
            emit_line(cg, "%s((void *)o->%s);", rc_retain_fn(t), path);
        } else if (strcmp(t, "str") != 0) {
            emit_line(cg, "if (o->%s) cb((void *)o->%s, ctx);", path, path);
        }
        return;
    }
    StructDef *sd = struct_find_canon(cg, t);
    if (is_opt(t)) {
        const char *in = opt_inner(t);
        if (!type_has_rc_fields(cg, in)) return;
        emit_line(cg, "if (o->%s.has) {", path);
        cg->indent++;
        emit_rc_value_op(cg, xasprintf("%s.v", path), in, mode);
        cg->indent--;
        emit_line(cg, "}");
        return;
    }
    if (is_result(t)) {
        char *tv, *te;
        result_te(t, &tv, &te);
        int hv = type_has_rc_fields(cg, tv);
        int he = type_has_rc_fields(cg, te);
        if (!hv && !he) return;
        emit_line(cg, "if (o->%s.ok) {", path);
        cg->indent++;
        if (hv) emit_rc_value_op(cg, xasprintf("%s.v", path), tv, mode);
        cg->indent--;
        emit_line(cg, "} else {");
        cg->indent++;
        if (he) emit_rc_value_op(cg, xasprintf("%s.e", path), te, mode);
        cg->indent--;
        emit_line(cg, "}");
        return;
    }
    if (is_tagged_enum(cg, t)) {
        EnumDef *ed = enum_find_canon(cg, t);
        if (!ed) return;
        emit_line(cg, "switch (o->%s.tag) {", path);
        cg->indent++;
        for (int v = 0; v < ed->nvariants; v++) {
            int any = 0;
            for (int f = 0; f < ed->v_ntypes[v]; f++) {
                if (type_has_rc_fields(cg, ed->v_types[v][f])) { any = 1; break; }
            }
            if (!any) continue;
            emit_line(cg, "case %d: {", (int)ed->values[v]);
            cg->indent++;
            for (int f = 0; f < ed->v_ntypes[v]; f++) {
                if (type_has_rc_fields(cg, ed->v_types[v][f]))
                    emit_rc_value_op(cg, xasprintf("%s.u.v%d._%d", path, v, f),
                                     ed->v_types[v][f], mode);
            }
            emit_line(cg, "break;");
            cg->indent--;
            emit_line(cg, "}");
        }
        emit_line(cg, "default: break;");
        cg->indent--;
        emit_line(cg, "}");
        return;
    }
    if (sd && !sd->is_gc) {
        for (int i = 0; i < sd->nfields; i++) {
            if (!type_has_rc_fields(cg, sd->ftypes[i])) continue;
            const char *fn = sanitize_ident(sd->fields[i]);
            const char *subp = path[0] ? xasprintf("%s.%s", path, fn) : fn;
            emit_rc_value_op(cg, subp, sd->ftypes[i], mode);
        }
    }
}

/* The functions a container calls on one slot holding an RC value
 * (runtime/sl_containers.c, sl_slot_op): drop, share and retain, each
 * spelled by rc_val_op_str like every other copy of that value, and the
 * table naming them, indexed by element kind - SL_ELEM_VAL. Emitted last,
 * after every body has asked elem_trace_flag for its kinds, as the
 * definition of sl_rt_register_elem_ops_all, which main() calls (declared
 * above it by emit_elem_ops_decl) before any container exists. */
static const char *elem_ops_qual(CG *cg) {
    return cg->split_emit_mode == 3 ? "" : "static ";
}

void emit_elem_ops_decl(CG *cg) {
    emit_line(cg, "%svoid sl_rt_register_elem_ops_all(void);", elem_ops_qual(cg));
}

void emit_elem_ops_register(CG *cg) {
    emit_line(cg, "    sl_rt_register_elem_ops_all();");
}

void emit_elem_ops_table(CG *cg) {
    static const char *const opname[3] = {"drop", "share", "retain"};
    static const int opmode[3] = {0, 1, 3};
    for (int i = 0; i < cg->n_elem_val; i++) {
        const char *t = cg->elem_val_types[i];
        const char *ct = ctype_of(cg, t);
        for (int o = 0; o < 3; o++) {
            emit_line(cg, "static void sl_eop%d_%s(void *_sl_p) { %s *_sl_e = "
                          "(%s *)_sl_p; %s}",
                      i, opname[o], ct, ct,
                      rc_val_op_str(cg, "(*_sl_e)", t, opmode[o]));
        }
        emit_line(cg, "static void sl_eop%d_visit(void *_sl_p, void (*cb)(void *, "
                      "void *), void *ctx) { %s *_sl_e = (%s *)_sl_p; (void)cb; "
                      "(void)ctx; (void)_sl_e; %s}",
                  i, ct, ct, rc_val_op_str(cg, "(*_sl_e)", t, 2));
    }
    if (cg->n_elem_val > 0) {
        emit_line(cg, "static const sl_elem_ops sl_elem_ops_table[%d] = {",
                  cg->n_elem_val);
        cg->indent++;
        for (int i = 0; i < cg->n_elem_val; i++) {
            char *name = c_string_literal(cg->elem_val_types[i]);
            emit_line(cg, "{ sl_eop%d_drop, sl_eop%d_share, sl_eop%d_retain, "
                          "sl_eop%d_visit, (uint32_t)sizeof(%s), %u, %s },",
                      i, i, i, i, ctype_of(cg, cg->elem_val_types[i]),
                      elem_hdr_flags(cg, cg->elem_val_types[i]), name);
        }
        cg->indent--;
        emit_line(cg, "};");
    }
    /* What a panic drops a local through when it has a drop flag
       (uw_drop_kind, SL_UW_DROP_BASE): the same drop a scope's end
       emits, as a function of the local's address. */
    for (int i = 0; i < cg->n_uw_drop; i++) {
        const char *t = cg->uw_drop_types[i];
        emit_line(cg, "static void sl_uwd%d(void *_sl_p) {", i);
        cg->indent++;
        emit_drop_ty(cg, xasprintf("(*(%s *)_sl_p)", ctype_of(cg, t)), t,
                     cg->uw_drop_stack[i]);
        cg->indent--;
        emit_line(cg, "}");
    }
    if (cg->n_uw_drop > 0) {
        emit_line(cg, "static void (*const sl_uw_drop_table[%d])(void *) = {",
                  cg->n_uw_drop);
        for (int i = 0; i < cg->n_uw_drop; i++)
            emit_line(cg, "    sl_uwd%d,", i);
        emit_line(cg, "};");
    }
    emit_line(cg, "%svoid sl_rt_register_elem_ops_all(void) {", elem_ops_qual(cg));
    if (cg->n_elem_val > 0)
        emit_line(cg, "    sl_rc_register_elem_ops(sl_elem_ops_table, %d);",
                  cg->n_elem_val);
    if (cg->n_uw_drop > 0)
        emit_line(cg, "    sl_uw_register_drops(sl_uw_drop_table, %d);",
                  cg->n_uw_drop);
    emit_line(cg, "}");
    emit_line(cg, "");
    cg->elem_val_emitted = cg->n_elem_val;
    cg->uw_drop_emitted = cg->n_uw_drop;
}

static void emit_tritier_type_table(CG *cg) {
    compute_struct_cycles(cg);
    if (cg->any_traced && cg->runtime_untraced) {
        fprintf(stderr, "slang: internal error: a cyclic type appeared after "
                        "the runtime was emitted without its guards\n");
        exit(1);
    }

    for (int i = 0; i < cg->structs.count; i++) {
        StructDef *sd = cg->structs.items[i];
        if (!struct_has_rc_fields(cg, sd))
            continue;
        char *m = mangle_struct(sd->canonical);
        const char *qual = (cg->split_emit_mode == 3) ? "" : "static ";
        if (cg->split_emit_mode == 3) {
            StrBuf *prev = cg_use_hdr(cg);
            emit_line(cg, "extern void sl_drop_%s(void *p);", m);
            emit_line(cg, "extern void sl_share_%s(void *p);", m);
            if (!sd->is_gc)
                emit_line(cg, "extern void sl_retain_val_%s(void *p);", m);
            if (sd->is_gc && sd->is_traced)
                emit_line(cg, "extern void sl_visit_%s(void *p, void (*cb)(void *, void *), void *ctx);", m);
            cg->out = prev;
            dev_unit_maybe_flush(cg, cg->dev_unit_target);
        }
        emit_line(cg, "%svoid sl_drop_%s(void *p) {", qual, m);
        cg->indent++;
        emit_line(cg, "%s *o = (%s *)p;", m, m);
        for (int f = 0; f < sd->nfields; f++) {
            if (type_has_rc_fields(cg, sd->ftypes[f]))
                emit_rc_value_op(cg, sanitize_ident(sd->fields[f]), sd->ftypes[f], 0);
        }
        cg->indent--;
        emit_line(cg, "}");
        emit_line(cg, "%svoid sl_share_%s(void *p) {", qual, m);
        cg->indent++;
        emit_line(cg, "%s *o = (%s *)p;", m, m);
        for (int f = 0; f < sd->nfields; f++) {
            if (type_has_rc_fields(cg, sd->ftypes[f]))
                emit_rc_value_op(cg, sanitize_ident(sd->fields[f]), sd->ftypes[f], 1);
        }
        cg->indent--;
        emit_line(cg, "}");
        if (!sd->is_gc) {
            emit_line(cg, "%svoid sl_retain_val_%s(void *p) {", qual, m);
            cg->indent++;
            emit_line(cg, "%s *o = (%s *)p;", m, m);
            for (int f = 0; f < sd->nfields; f++) {
                if (type_has_rc_fields(cg, sd->ftypes[f]))
                    emit_rc_value_op(cg, sanitize_ident(sd->fields[f]), sd->ftypes[f], 3);
            }
            cg->indent--;
            emit_line(cg, "}");
        }
        if (sd->is_gc && sd->is_traced) {
            emit_line(cg, "%svoid sl_visit_%s(void *p, void (*cb)(void *, void *), void *ctx) {", qual, m);
            cg->indent++;
            emit_line(cg, "%s *o = (%s *)p;", m, m);
            for (int f = 0; f < sd->nfields; f++) {
                if (type_has_rc_fields(cg, sd->ftypes[f]))
                    emit_rc_value_op(cg, sanitize_ident(sd->fields[f]), sd->ftypes[f], 2);
            }
            cg->indent--;
            emit_line(cg, "}");
        }
        emit_line(cg, "");
    }

    int count = cg->structs.count + 7; /* SL_TID_USER_BASE + nstructs */
    if (cg->split_emit_mode == 3) {
        StrBuf *prev = cg_use_hdr(cg);
        emit_line(cg, "extern const sl_type_desc sl_tritier_type_table[%d];", count);
        cg->out = prev;
        emit_line(cg, "const sl_type_desc sl_tritier_type_table[%d] = {", count);
    } else {
        emit_line(cg, "static const sl_type_desc sl_tritier_type_table[%d] = {", count);
    }
    cg->indent++;
    emit_line(cg, "{ NULL, NULL, NULL, 0, 0, \"raw\" },");
    emit_line(cg, "{ sl_drop_arr, sl_share_arr, sl_visit_arr, (uint32_t)sizeof(sl_arr), 0, \"arr\" },");
    emit_line(cg, "{ sl_drop_map, sl_share_map, sl_visit_map, (uint32_t)sizeof(sl_map), 0, \"map\" },");
    emit_line(cg, "{ NULL, NULL, NULL, (uint32_t)sizeof(sl_bytes), 0, \"bytes\" },");
    emit_line(cg, "{ sl_drop_chan, NULL, NULL, (uint32_t)sizeof(sl_chan), 0, \"chan\" },");
    emit_line(cg, "{ sl_drop_mutex, NULL, NULL, (uint32_t)sizeof(sl_mutex), 0, \"mutex\" },");
    emit_line(cg, "{ sl_drop_join, sl_share_join, NULL, (uint32_t)sizeof(sl_join), 0, \"join\" },");
    for (int i = 0; i < cg->structs.count; i++) {
        StructDef *sd = cg->structs.items[i];
        char *m = mangle_struct(sd->canonical);
        /* A value struct's row is used by its `gc T` boxes (box_expr):
           dropping or sharing the box acts on the fields inside it. */
        int has_rc = struct_has_rc_fields(cg, sd);
        const char *drop_fn  = has_rc ? xasprintf("sl_drop_%s", m) : "NULL";
        const char *share_fn = has_rc ? xasprintf("sl_share_%s", m) : "NULL";
        const char *visit_fn = (has_rc && sd->is_gc && sd->is_traced)
                                   ? xasprintf("sl_visit_%s", m) : "NULL";
        const char *flags    = xasprintf("%u", struct_hdr_flags(sd));
        emit_line(cg, "{ %s, %s, %s, (uint32_t)sizeof(%s), %s, \"%s\" },",
                  drop_fn, share_fn, visit_fn, m, flags, sd->canonical);
    }
    cg->indent--;
    emit_line(cg, "};");
    emit_line(cg, "");
}

/* Emit C definitions for every monomorphized opt/result instantiation
 * discovered during generation. Runs after struct bodies, so an opt
 * body holding a plain struct by value sees a complete type.
 * Value-type result bodies are NOT emitted here: they share struct
 * bodies' dependency ordering (each can hold the other by value)
 * and were already emitted by emit_struct_and_value_res_types, so
 * they are skipped. */

/* Forward-declares every opt/result instantiation discovered so far
 * (as an incomplete named-struct typedef) so later bodies can name
 * them. Bodies follow in dependency order via
 * emit_struct_and_value_res_types (structs and value-type results
 * can hold each other by value) and emit_opt_res_types (everything
 * else only holds pointers). Must run before either. */
static int res_inst_is_value(CG *cg, ResInst *r) {
    (void)cg;
    (void)r;
    return 1;   /* every result is held by value; see type_is_gc_ptr */
}

/* A by-value body whose bytes are all named members.
 *
 * Implicit padding is never written: `(T){ .ok = false, .e = ... }`
 * leaves the 7 bytes after a result's `bool ok` holding whatever the stack
 * held, and copies carry them into list, map and channel slots. A map
 * hashes and compares a non-string key byte for byte (sl_map_find), so a
 * key with stale padding misses. (Added for the tracing collector, whose
 * word scan read stale padding as pointers.)
 *
 * So the C compiler measures the natural layout on a shadow struct, and the
 * body fills every gap with a named array sized from it: the same layout,
 * no padding, and a designated initializer (or `= {0}`) zeroes the arrays
 * like any other unnamed member. A gap of zero is a zero-length array (gcc
 * and clang extension). Bodies holding no references stay as they were. */
static void emit_value_body(CG *cg, const char *cname, int has_roots, int n,
                            const char *const *ctypes, const char *const *names) {
    if (!has_roots) {
        emit_line(cg, "struct %s {", cname);
        cg->indent++;
        for (int i = 0; i < n; i++)
            emit_line(cg, "%s %s;", ctypes[i], names[i]);
        cg->indent--;
        emit_line(cg, "};");
        emit_line(cg, "");
        return;
    }
    emit_line(cg, "struct %s__sl_shape {", cname);
    cg->indent++;
    for (int i = 0; i < n; i++)
        emit_line(cg, "%s %s;", ctypes[i], names[i]);
    cg->indent--;
    emit_line(cg, "};");
    emit_line(cg, "struct %s {", cname);
    cg->indent++;
    for (int i = 0; i < n; i++) {
        emit_line(cg, "%s %s;", ctypes[i], names[i]);
        if (i + 1 < n)
            emit_line(cg,
                      "unsigned char _sl_pad%d[offsetof(struct %s__sl_shape, %s) - "
                      "offsetof(struct %s__sl_shape, %s) - sizeof(%s)];",
                      i, cname, names[i + 1], cname, names[i], ctypes[i]);
        else
            emit_line(cg,
                      "unsigned char _sl_pad%d[sizeof(struct %s__sl_shape) - "
                      "offsetof(struct %s__sl_shape, %s) - sizeof(%s)];",
                      i, cname, cname, names[i], ctypes[i]);
    }
    cg->indent--;
    emit_line(cg, "};");
    emit_line(cg, "_Static_assert(sizeof(struct %s) == sizeof(struct %s__sl_shape), "
                  "\"%s: explicit padding changed the layout\");",
              cname, cname, cname);
    emit_line(cg, "");
}

static void emit_res_struct_body(CG *cg, ResInst *r) {
    const char *ctypes[3] = {"bool", ctype_of(cg, r->tv), ctype_of(cg, r->te)};
    const char *names[3] = {"ok", "v", "e"};
    emit_value_body(cg, r->cname,
                    type_has_gc_roots(cg, r->tv) || type_has_gc_roots(cg, r->te),
                    3, ctypes, names);
}

/* One payload of a value-type result body: pull in whatever its
 * by-value field needs. A plain-struct payload goes through the
 * struct phase's own state array; a nested value-type result
 * recurses here (its own body_state catches cycles). Pointer-held
 * payloads (gc structs, containers) and scalars need
 * nothing: an incomplete typedef or the prelude already covers
 * them. */
static void emit_res_value_dep(CG *cg, const char *t, unsigned char *sstate,
                               int line) {
    StructDef *sd = struct_find_canon(cg, t);
    if (sd) {
        if (!sd->is_gc)
            emit_struct_body(cg, sd, sstate);
        return;
    }
    EnumDef *ed = enum_find_canon(cg, t);
    if (ed && ed->has_payload) {
        emit_enum_body(cg, ed, sstate, line);
        return;
    }
    ResInst *inner = res_find(cg, t);
    if (inner && res_inst_is_value(cg, inner))
        emit_res_value_body(cg, inner, sstate, line);
    OptInst *oi = opt_find(cg, t);
    if (oi)
        emit_opt_value_body(cg, oi, sstate, line);
}

void emit_value_dep(CG *cg, const char *t, unsigned char *sstate, int line) {
    emit_res_value_dep(cg, t, sstate, line);
}

/* An opt is held by value ({ has, v }), so its payload's body comes
 * first, like a result's. A cycle back to it is a type that holds itself
 * by value. */
static void emit_opt_value_body(CG *cg, OptInst *o, unsigned char *sstate,
                                int line) {
    if (o->body_state == 2)
        return;
    if (o->body_state == 1)
        cg_error(line,
                 "cannot lay out opt[%s]: it contains itself by value, which "
                 "would need an infinitely large value; make the type that "
                 "holds it back a gc struct",
                 o->inner);
    o->body_state = 1;
    emit_res_value_dep(cg, o->inner, sstate, line);
    const char *ctypes[2] = {"bool", ctype_of(cg, o->inner)};
    const char *names[2] = {"has", "v"};
    emit_value_body(cg, o->cname, type_has_gc_roots(cg, o->inner), 2, ctypes,
                    names);
    o->body_state = 2;
}

static void emit_res_value_body(CG *cg, ResInst *r, unsigned char *sstate,
                                int line) {
    if (r->body_state == 2)
        return;
    if (r->body_state == 1)
        cg_error(line,
                 "cannot lay out result[%s, %s]: it contains itself by "
                 "value, which would need an infinitely large value; hold "
                 "one side in an opt[...], or make it a gc struct",
                 r->tv, r->te);
    r->body_state = 1;
    emit_res_value_dep(cg, r->tv, sstate, line);
    emit_res_value_dep(cg, r->te, sstate, line);
    emit_res_struct_body(cg, r);
    r->body_state = 2;
}

/* The slang fn type a declared function would have as a VALUE.
 * Methods are excluded: they take a receiver that the type does not
 * name, and `spawn` already draws the same line. */
char *fn_type_of_sig(CG *cg, FuncSig *sig) {
    StrBuf b;
    (void)cg;
    sb_init(&b);
    sb_append(&b, "fn(");
    for (int i = 0; i < sig->nparams; i++) {
        if (i)
            sb_append(&b, ",");
        sb_append(&b, sig->param_slang[i]);
    }
    sb_append(&b, ")");
    if (sig->ret_slang) {
        sb_append(&b, "->");
        sb_append(&b, sig->ret_slang);
    }
    return b.data;
}

/* Typedefs for every fn type, emitted once, before anything can use
 * one. C puts the declarator's name INSIDE a function-pointer type
 * ("R (*f)(A)"), so there is no way to splice one into this codegen's
 * "<ctype> <name>" shape without a typedef standing in for it.
 *
 * The table has to be COMPLETE by the time this runs, because output
 * is written sequentially -- a type discovered later would be used
 * before its typedef exists. Signature and struct-field annotations are
 * already canonicalised earlier (which registers them); what this adds
 * is every declared function's own value type, which is the only other
 * way a fn type can enter a program (a function value's type is by
 * construction the type of some declared function). A type that still
 * escaped both would not miscompile silently -- it would be an
 * undeclared C identifier, which the build and the suite's warning
 * sweep both fail on loudly. */
void emit_fn_types(CG *cg) {
    for (int i = 0; i < cg->sigs.count; i++) {
        FuncSig *sig = cg->sigs.items[i];
        if (sig->method_of)
            continue;
        fn_cname(cg, fn_type_of_sig(cg, sig));
    }
    if (cg->fns.count == 0)
        return;
    for (int i = 0; i < cg->fns.count; i++) {
        FnInst *f = &cg->fns.items[i];
        char **ps, *r;
        int np = fn_parts(f->slang, &ps, &r);
        StrBuf params;
        sb_init(&params);
        if (np <= 0) {
            sb_append(&params, "void");
        } else {
            for (int j = 0; j < np; j++) {
                if (j)
                    sb_append(&params, ", ");
                sb_append(&params, ctype_of(cg, ps[j]));
            }
        }
        emit_line(cg, "typedef %s (*%s)(%s); /* %s */",
                  r ? ctype_of(cg, r) : "void", f->cname, params.data,
                  f->slang);
    }
    emit_line(cg, "");
}

static void emit_opt_res_forward_decls_filtered(CG *cg, int native_only) {
    for (int i = 0; i < cg->opts.count; i++) {
        if (native_only >= 0 && cg->opts.items[i].is_native != native_only)
            continue;
        emit_line(cg, "typedef struct %s %s;", cg->opts.items[i].cname,
                  cg->opts.items[i].cname);
    }
    for (int i = 0; i < cg->res.count; i++) {
        if (native_only >= 0 && cg->res.items[i].is_native != native_only)
            continue;
        emit_line(cg, "typedef struct %s %s;", cg->res.items[i].cname,
                  cg->res.items[i].cname);
    }
}

void emit_opt_res_forward_decls(CG *cg) {
    emit_opt_res_forward_decls_filtered(cg, -1);
}

void emit_opt_res_types(CG *cg) {
    /* opt bodies: emitted with the structs and results, in dependency
     * order (emit_struct_and_value_res_types) */
    for (int i = 0; i < cg->res.count; i++) {
        ResInst *r = &cg->res.items[i];
        if (cg->split_emit_mode >= 2 && r->is_native)
            continue;
        if (res_inst_is_value(cg, r))
            continue;
        emit_res_struct_body(cg, r);
    }
}

/* The spawned task's references to its arguments. The spawn site took one
 * for each (rc_publish + rc_store_retain, or a fresh value handed over);
 * the callee only borrows its parameters, like any call. Released after
 * it returns, before the join is finished, so a joiner that drops the
 * last other reference sees the task's gone. Without this every spawn
 * leaked what it was passed. */
/* A spawned call's arguments are its trampoline's, released after the call
 * returns (emit_spawn_args_release); a panic in it never returns, so they
 * go in a panic-unwind frame of the trampoline's own, linked for the call.
 * `after` 0 links it before the call, 1 unlinks it after. */
static void emit_spawn_args_uw(CG *cg, FuncSig *sig, int after) {
    int n = 0;
    for (int j = 0; j < sig->nparams; j++) {
        const char *pt = sig->param_slang[j];
        if (type_is_rc_managed(cg, pt) || type_is_rc_value(cg, pt))
            n++;
    }
    if (!n)
        return;
    if (after) {
        emit_line(cg, "sl_rt_cur()->uw_top = _sl_uw.prev;");
        return;
    }
    emit_line(cg, "sl_uw_slot _sl_uws[%d];", n);
    emit_line(cg, "sl_uw_frame _sl_uw = { sl_rt_cur()->uw_top, _sl_uws, %d, 1 };", n);
    int k = 0;
    for (int j = 0; j < sig->nparams; j++) {
        const char *pt = sig->param_slang[j];
        if (type_is_rc_managed(cg, pt))
            emit_line(cg, "_sl_uws[%d] = (sl_uw_slot){ (void *)&_sl_a->a%d, 3, (uint32_t)sizeof(void *) };",
                      k++, j);
        else if (type_is_rc_value(cg, pt))
            emit_line(cg, "_sl_uws[%d] = (sl_uw_slot){ (void *)&_sl_a->a%d, %d, (uint32_t)sizeof(%s) };",
                      k++, j, elem_trace_flag(cg, pt), ctype_of(cg, pt));
    }
    emit_line(cg, "sl_rt_cur()->uw_top = &_sl_uw;");
}

static void emit_spawn_args_release(CG *cg, FuncSig *sig) {
    for (int j = 0; j < sig->nparams; j++) {
        char *rel = rc_val_op_str(cg, xasprintf("_sl_a->a%d", j),
                                  sig->param_slang[j], 0);
        if (rel[0])
            emit_line(cg, "%s", rel);
    }
}

static void mark_native_opt(CG *cg, const char *inner) {
    const char *cn = opt_cname(cg, inner);
    for (int i = 0; i < cg->opts.count; i++) {
        if (cg->opts.items[i].cname == cn) {
            cg->opts.items[i].is_native = 1;
            return;
        }
    }
}

static void mark_native_res(CG *cg, const char *tv, const char *te) {
    const char *cn = res_cname(cg, tv, te);
    for (int i = 0; i < cg->res.count; i++) {
        if (cg->res.items[i].cname == cn) {
            cg->res.items[i].is_native = 1;
            return;
        }
    }
}

static void emit_native_opt_res_defs(CG *cg) {
    for (int i = 0; i < cg->opts.count; i++) {
        OptInst *o = &cg->opts.items[i];
        if (!o->is_native)
            continue;
        const char *ctypes[2] = {"bool", ctype_of(cg, o->inner)};
        const char *names[2] = {"has", "v"};
        emit_value_body(cg, o->cname, type_has_gc_roots(cg, o->inner), 2,
                        ctypes, names);
    }
    for (int i = 0; i < cg->res.count; i++) {
        ResInst *r = &cg->res.items[i];
        if (!r->is_native)
            continue;
        emit_res_struct_body(cg, r);
    }
}

/* Some native runtimes unconditionally reference a fixed set of
 * opt/result instantiations regardless of which of their functions
 * the slang program actually calls or how it uses their return
 * values (net: i32/str, bytes/str, bool/str for its handles/recv/
 * nonblock; proc: opt[str] for getenv, result[str,str] for cwd); register them whenever the
 * owning package is imported so their typedefs always exist
 * alongside the runtime code that references them. */
/* The reactor (park a task until an fd is ready) lives in sl_net.c, so
 * anything that waits on an fd needs that runtime spliced in and started:
 * net, `link`, and `io` (which waits for stdin the same way). */
static int needs_reactor(CG *cg) {
    return want_pkg(cg, "net") || want_pkg(cg, "io") || want_pkg(cg, "proc") || cg->want_fswatch || cg->want_link;
}

void force_native_result_types(CG *cg) {
    if (needs_reactor(cg)) {
        mark_native_res(cg, "i32", "str");
        mark_native_res(cg, "bytes", "str");
        mark_native_res(cg, "bool", "str");
        mark_native_res(cg, "link", "fault");
        mark_native_res(cg, "int", "fault");
        mark_native_res(cg, "int", "str"); /* net.get_opt */
        mark_native_res(cg, "[bytes]", "str"); /* net.recv_from, recv_batch_until */
        mark_native_res(cg, "str", "str"); /* net.local_addr, peer_addr */
        mark_native_res(cg, "[i32]", "str"); /* net.unix_pair */
        /* cg->want_tls is only known for certain after the dry run
         * has walked every statement (same "populate now, read back
         * on the real run" pattern as opts/res/spawns above) */
        if (cg->want_tls)
            mark_native_res(cg, "rawptr", "str");
        mark_native_res(cg, "int", "str"); /* net.send_file */
    }
    if (cg->want_dns)
        mark_native_res(cg, "[str]", "str");
    if (want_pkg(cg, "proc")) {
        mark_native_opt(cg, "str");
        mark_native_res(cg, "str", "str");
        mark_native_res(cg, "int", "str");
        mark_native_res(cg, "bool", "str");
    }
    if (want_pkg(cg, "fs")) {
        mark_native_res(cg, "i32", "str");
        mark_native_res(cg, "bytes", "str");
        mark_native_res(cg, "bool", "str");
        mark_native_res(cg, "str", "str"); /* realpath */
    }
    if (want_pkg(cg, "crypto")) {
        mark_native_res(cg, "bytes", "str");
        mark_native_res(cg, "bool", "str");
        mark_native_res(cg, "str", "str");   /* rsa_generate's PEM */
        mark_native_res(cg, "[str]", "str"); /* x509_fields */
    }
    if (want_pkg(cg, "sql")) {
        mark_native_res(cg, "rawptr", "str");
        mark_native_res(cg, "bool", "str");
        mark_native_res(cg, "int", "str");
    }
    if (want_pkg(cg, "regex")) {
        mark_native_res(cg, "rawptr", "str");
    }
    if (want_pkg(cg, "strings")) {
        /* split returns [str]; nothing here is fallible, so no result
           instantiations are needed. */
        (void)0;
    }
    if (want_pkg(cg, "encoding")) {
        /* encoders are infallible (any byte string has a hex form);
           decoders take input the program did not produce, so each
           yields result[_, str]. query_get is opt because a missing
           parameter is absent data, not bad data -- the README's
           opt-vs-result rule. */
        mark_native_res(cg, "bytes", "str");
        mark_native_res(cg, "str", "str");
        mark_native_res(cg, "float", "str");
        /* json_tape */
        mark_native_res(cg, "[int]", "str");
        mark_native_opt(cg, "str");
    }
    if (want_pkg(cg, "compress")) {
        /* one-shot entry points return result[bytes, str]; streaming zstd/brotli/lz4
           writers and readers return result[rawptr, str] */
        mark_native_res(cg, "bytes", "str");
        mark_native_res(cg, "rawptr", "str");
    }
    if (want_pkg(cg, "unicode")) {
        /* encode: a code point with no str (a surrogate, U+0000, out of
           range) is absent, not an error */
        mark_native_opt(cg, "str");
    }
    if (want_pkg(cg, "io")) {
        mark_native_opt(cg, "str");
        mark_native_opt(cg, "int");
        mark_native_res(cg, "opt[str]", "str");
        mark_native_res(cg, "bytes", "str");
        mark_native_res(cg, "bool", "str");
    }
    if (want_pkg(cg, "os")) {
        mark_native_res(cg, "bool", "str");
        mark_native_res(cg, "int", "str");
        mark_native_res(cg, "str", "str");
        mark_native_res(cg, "[str]", "str");
    }
}

/* Emit the native-package runtime sections that this program needs,
 * based on which native packages were imported. Must run after
 * emit_opt_res_types so the fixed result/opt instantiations exist. */
void emit_native_runtime(CG *cg) {
    int want_time = want_pkg(cg, "time");
    int want_net = needs_reactor(cg);
    int want_proc = want_pkg(cg, "proc");
    int want_fs = want_pkg(cg, "fs");
    int want_log = want_pkg(cg, "log");
    int want_crypto = want_pkg(cg, "crypto");
    int want_sql = want_pkg(cg, "sql");
    int want_regex = want_pkg(cg, "regex");
    int want_os = want_pkg(cg, "os");
    int want_io = want_pkg(cg, "io");
    int want_strings = want_pkg(cg, "strings");
    int want_encoding = want_pkg(cg, "encoding");
    int want_compress = want_pkg(cg, "compress");
    int want_math = want_pkg(cg, "math");
    int want_unicode = want_pkg(cg, "unicode");
    int want_vec = want_pkg(cg, "math/vec");
    int want_c = want_pkg(cg, "c");
    if (!want_time && !want_net && !want_proc && !want_fs && !want_log &&
        !want_crypto && !want_sql && !want_regex && !want_os &&
        !want_io && !want_strings && !want_encoding && !want_compress &&
        !want_math && !want_unicode && !want_vec && !want_c &&
        !cg->want_blocking && !cg->ncallbacks && !cg->nexports)
        return;
    if (cg->want_blocking)
        emit_runtime_file(cg, "sl_blocking.c");
    if (cg->ncallbacks || cg->nexports)
        emit_runtime_file(cg, "sl_callback.c");
    if (want_time)
        emit_runtime_file(cg, "sl_time.c");
    if (want_net && cg->want_dns)
        emit_line(cg, "#define SLANG_NET_DNS 1");
    if (want_net && cg->want_dns)
        emit_runtime_file(cg, "sl_dns.c");
    if (want_net) {
        emit_runtime_file(cg, "sl_resolver.c");
        emit_runtime_file(cg, "sl_net.c");
    }
    if (cg->want_tls)
        emit_runtime_file(cg, "sl_tls.c");
    if (cg->want_quic)
        emit_runtime_file(cg, "sl_quic.c");
    if (want_proc)
        emit_runtime_file(cg, "sl_proc.c");
    if (want_fs)
        emit_runtime_file(cg, "sl_fs.c");
    if (want_log)
        emit_runtime_file(cg, "sl_log.c");
    /* With the reactor present, argon2id parks the task and derives on a
       kdf thread (sl_crypto.c); without it, it derives inline. */
    if (want_crypto && want_net)
        emit_line(cg, "#define SL_HAVE_REACTOR 1");
    if (want_crypto)
        emit_runtime_file(cg, "sl_crypto.c");
    if (want_crypto && cg->want_x509)
        emit_runtime_file(cg, "sl_x509.c"); /* after sl_crypto.c: uses its helpers */
    if (want_sql)
        emit_runtime_file(cg, "sl_sql.c");
    if (want_regex)
        emit_runtime_file(cg, "sl_regex.c");
    if (want_os && cg->want_fswatch)
        emit_line(cg, "#define SLANG_OS_WATCH 1");
    if (want_os)
        emit_runtime_file(cg, "sl_os.c");
    if (want_io)
        emit_runtime_file(cg, "sl_io.c"); /* after sl_net.c: uses its reactor */
    if (want_strings)
        emit_runtime_file(cg, "sl_strings.c");
    if (want_encoding)
        emit_runtime_file(cg, "sl_encoding.c");
    if (want_compress) {
        if (cg->want_compress_ext & 2)
            emit_line(cg, "#define SLANG_COMPRESS_ZSTD 1");
        if (cg->want_compress_ext & 4)
            emit_line(cg, "#define SLANG_COMPRESS_BROTLI 1");
        if (cg->want_compress_ext & 8)
            emit_line(cg, "#define SLANG_COMPRESS_LZ4 1");
        emit_runtime_file(cg, "sl_compress.c");
    }
    if (want_math)
        emit_runtime_file(cg, "sl_math.c");
    if (want_c)
        emit_runtime_file(cg, "sl_c.c");
    if (want_vec)
        emit_runtime_file(cg, "sl_vec.c");
    /* The tables before the code that reads them: one translation unit,
       declare before use. */
    if (want_unicode) {
        emit_runtime_file(cg, "sl_unicode_tables.c");
        emit_runtime_file(cg, "sl_unicode.c");
    }
}

/* Emit the args-struct + task entry function for every distinct
 * 'spawn' target discovered while generating. Must run before any
 * function body that spawns one references it by name.
 *
 * Tier 11 third slice: this used to also emit an outer pthread entry
 * point (%s(void *_sl_raw)) that registered the OS thread with the
 * collector, ran %s_entry to completion via sl_ctx_switch, and
 * unregistered on the way out -- one real OS thread per spawned task,
 * created fresh by ST_SPAWN's own pthread_create call (stmt.c). Under
 * the worker pool, a task's entry function is submitted to
 * sl_task_submit (sl_pool.c) instead, which already owns exactly
 * that registration/switch/unregistration lifecycle for whichever
 * pooled OS thread ends up running it -- the outer trampoline became
 * genuinely dead code, not merely unused, and was deleted along with
 * it rather than left as an inert leftover. Only %s_entry remains. */
void emit_spawn_trampolines(CG *cg) {
    for (int i = 0; i < cg->spawns.count; i++) {
        SpawnShape *s = &cg->spawns.items[i];
        /* A value shape knows the signature but not the target: the
         * function pointer rides in the args struct and the trampoline
         * calls through it. Everything else about the two is identical,
         * because the name was only ever used to recover the signature
         * this fn type already carries. */
        /* s->sig is the signature this shape was built from. It used to
         * be looked up again here by (pkg, name), which cannot find an
         * instance of a generic function -- sig_find_in excludes them,
         * because every instance shares that name. */
        FuncSig *sig = s->fntype
                           ? fn_sig_of_type(cg, s->fntype,
                                            "<function value>", 0)
                           : s->sig;
        char *callee = s->fntype ? xstrdup("_sl_a->fn") : mangle_sig(sig);

        StrBuf *prev = cg_use_hdr(cg);
        emit_line(cg, "typedef struct {");
        cg->indent++;
        emit_line(cg, "sl_join *join;");
        if (s->fntype)
            emit_line(cg, "%s fn;", ctype_of(cg, s->fntype));
        for (int j = 0; j < sig->nparams; j++)
            emit_line(cg, "%s a%d;", ctype_of(cg, sig->param_slang[j]), j);
        cg->indent--;
        emit_line(cg, "} %s;", s->sname);
        if (cg->split_emit_mode == 3) {
            emit_line(cg, "extern void %s_inline(void *_sl_raw);", s->tname);
            emit_line(cg, "extern void %s_entry(void *_sl_raw);", s->tname);
        }
        emit_line(cg, "");
        cg->out = prev;

        dev_unit_maybe_flush(cg, cg->dev_unit_target);

        /* Tier 11: the spawned function's own body runs on a task-owned
         * buffer (sl_task_stack_init) instead of directly on a pthread's
         * OS-provided stack -- %s_entry is the sl_ctx_make entry point,
         * switched into by whichever pooled worker (sl_pool.c)
         * dequeues this task, and switched back out of once the user
         * function returns, mirroring main()/sl_main_task_entry
         * exactly. */
        /* The same call for a joined spawn run in place (sl_protect_run,
         * EX_SPAWN in expr.c): no task to set up or leave, so the join is
         * all it touches. A void target finishes the join too -- nothing
         * else would. */
        {
            StrBuf iargs;
            sb_init(&iargs);
            for (int j = 0; j < sig->nparams; j++) {
                if (j)
                    sb_append(&iargs, ", ");
                sb_append(&iargs, xasprintf("_sl_a->a%d", j));
            }
            emit_line(cg,
                      cg->split_emit_mode == 3
                          ? "void %s_inline(void *_sl_raw) {"
                          : "__attribute__((unused)) static void %s_inline(void *_sl_raw) {",
                      s->tname);
            cg->indent++;
            emit_line(cg, "%s *_sl_a = (%s *)_sl_raw;", s->sname, s->sname);
            emit_spawn_args_uw(cg, sig, 0);
            if (sig->ret_slang) {
                emit_line(cg, "%s _sl_rv = %s(%s);", ctype_of(cg, sig->ret_slang),
                          callee, iargs.data ? iargs.data : "");
                emit_spawn_args_uw(cg, sig, 1);
                emit_spawn_args_release(cg, sig);
                emit_line(cg, "sl_join_finish(_sl_a->join, &_sl_rv);");
            } else {
                emit_line(cg, "%s(%s);", callee, iargs.data ? iargs.data : "");
                emit_spawn_args_uw(cg, sig, 1);
                emit_spawn_args_release(cg, sig);
                emit_line(cg, "sl_join_finish(_sl_a->join, NULL);");
            }
            cg->indent--;
            emit_line(cg, "}");
            emit_line(cg, "");
        }
        emit_line(cg, "%svoid %s_entry(void *_sl_raw) {",
                  cg->split_emit_mode == 3 ? "" : "static ", s->tname);
        cg->indent++;
        emit_line(cg, "%s *_sl_a = (%s *)_sl_raw;", s->sname, s->sname);
        emit_line(cg, "sl_join *_sl_j = _sl_a->join;");
        emit_line(cg, "if (_sl_j) sl_rt_cur()->join = _sl_j;");
        StrBuf args;
        sb_init(&args);
        for (int j = 0; j < sig->nparams; j++) {
            if (j)
                sb_append(&args, ", ");
            sb_append(&args, xasprintf("_sl_a->a%d", j));
        }
        emit_spawn_args_uw(cg, sig, 0);
        if (sig->ret_slang) {
            emit_line(cg, "%s _sl_rv = %s(%s);", ctype_of(cg, sig->ret_slang),
                      callee, args.data);
            emit_spawn_args_uw(cg, sig, 1);
            emit_spawn_args_release(cg, sig);
            emit_line(cg, "if (_sl_j) sl_join_finish(_sl_j, &_sl_rv);");
        } else {
            emit_line(cg, "%s(%s);", callee, args.data);
            emit_spawn_args_uw(cg, sig, 1);
            emit_spawn_args_release(cg, sig);
        }
        emit_line(cg, "if (_sl_j) sl_rt_cur()->join = NULL;");
        /* The task's own reference to its join, taken at the spawn site
           (EX_SPAWN); a panicking task drops it in sl_rt_fail. */
        emit_line(cg, "if (_sl_j) sl_release((void *)_sl_j);");
        /* Also decremented inside sl_rt_error's non-main-thread path,
         * since a task that panics never reaches this line -- both
         * paths must decrement exactly once. */
        /* the task's cycle roots, collected on the task before it is
           counted finished (sl_orc_task_done) */
        emit_line(cg, "sl_orc_task_done();");
        emit_line(cg, "sl_rt_active_spawns_dec();");
        /* Tier 11 eighth slice: bracketed -- see sl_rt_error's own
         * identical bracket and comment (sl_core.c) for the exact
         * hazard this closes, sharpened for this specific call site: an
         * async signal landing mid-sl_ctx_switch, AFTER some but not all
         * of its own callee-saved-register pushes but BEFORE its
         * `mov %rsi,%rsp` has executed, diverts this task through the
         * async trampoline instead. sl_rt_native_rsp -- %rsi's argument
         * value here -- is _Thread_local: read ONCE, into a register,
         * when this call's arguments are evaluated, on WHICHEVER worker
         * thread first ran this task. The trampoline's own full-register
         * save/restore faithfully preserves that already-loaded %rsi
         * value across the suspension, so if this task is later resumed
         * on a DIFFERENT worker (routine here -- any idle worker may
         * dequeue any queued task), the resumed code finishes THIS SAME,
         * now-stale sl_ctx_switch call and switches the NEW thread onto
         * the ORIGINAL thread's own native scheduler stack -- two OS
         * threads on one stack. Every spawned task hits this exact call
         * exactly once, on completion, making it the single most-executed
         * unbracketed switch in a task-heavy workload -- root-caused via
         * concurrent_compute's own crashes (map/chan/array corruption in
         * completely unrelated code, the signature of a hijacked native
         * stack, not a clean fault at the bug's own site).
         *
         * SL_RT_TLS_CUR, not a bare sl_rt_current_task: with the user
         * function inlined, GCC on aarch64 read the thread pointer once
         * at entry and used it here, after the task had moved workers
         * (SL_RT_TLS_ADDR_FN's comment, runtime/sl_core.c). */
        emit_line(cg, "sl_rt_preempt_disable();");
        emit_line(cg, "sl_task *_sl_fin = SL_RT_TLS_CUR();");
        emit_line(cg, "SL_SWITCH_TO_NATIVE(_sl_fin);");
        emit_line(cg, "sl_ctx_switch(&_sl_fin->rsp, SL_RT_TLS_NATIVE_RSP());");
        emit_line(cg, "fprintf(stderr, \"slang: internal error: spawn task entry \"");
        emit_line(cg, "                \"resumed after switching back -- unreachable\\n\");");
        emit_line(cg, "abort(); /* genuinely unreachable -- a can't-happen guard, never");
        emit_line(cg, "            routed through sl_rt_error's panic-recovery machinery */");
        cg->indent--;
        emit_line(cg, "}");
        emit_line(cg, "");
    }
}

void gen_prototypes(CG *cg, Package *pkgs, int npkgs) {
    int any = 0;
    FuncCursor fc;
    func_cursor_init(&fc);
    /* An `extern fn` is declared under a C name of its own, bound to the
     * real symbol with an assembler label: a header the runtime includes
     * may already declare the same name with other C types (strlen's
     * size_t and const char *), and a second prototype would not compile.
     * __USER_LABEL_PREFIX__ is the platform's symbol prefix ("_" on
     * macOS, none on Linux). */
    emit_line(cg, "#define SL_X_STR2(x) #x");
    emit_line(cg, "#define SL_X_STR(x) SL_X_STR2(x)");
    emit_line(cg, "#define SL_X_SYM(n) SL_X_STR(__USER_LABEL_PREFIX__) n");
    FuncSig **seen_ext = NULL;
    int nseen_ext = 0, cap_ext = 0;
    /* plain functions (including `extern fn`) then methods, per package */
    while (func_cursor_next(cg, pkgs, npkgs, &fc, 1)) {
        FuncDecl *f = fc.fn;
        FuncSig *sig = fc.sig;
        StrBuf params;
        sb_init(&params);
        if (f->is_extern) {
            int seen = 0;
            for (int k = 0; k < nseen_ext; k++) {
                if (!strcmp(seen_ext[k]->name, f->name)) {
                    seen |= !strcmp(extern_sym(seen_ext[k]), extern_sym(sig));
                    /* NULL is an answer in one of them and a panic in the
                       other: one of the two is wrong about the function */
                    if (extern_ret_is_opt_str(seen_ext[k]->ret_slang) !=
                        extern_ret_is_opt_str(sig->ret_slang)) {
                        diag_file = sig->file;
                        cg_error(sig->line,
                                 "extern fn '%s' is declared with two return "
                                 "types: '%s' here and '%s' in package '%s'; "
                                 "declare both '-> opt[str]'",
                                 f->name,
                                 sig->ret_slang ? sig->ret_slang : "nothing",
                                 seen_ext[k]->ret_slang
                                     ? seen_ext[k]->ret_slang
                                     : "nothing",
                                 seen_ext[k]->pkg);
                    }
                    if (seen)
                        break;
                }
            }
            if (seen)
                continue;
            if (nseen_ext == cap_ext) {
                cap_ext = cap_ext ? cap_ext * 2 : 16;
                seen_ext = (FuncSig **)xrealloc(
                    seen_ext, (size_t)cap_ext * sizeof(FuncSig *));
            }
            seen_ext[nseen_ext++] = sig;

            /* Bind the raw C symbol under `sl_xraw_<name>` and wrap it in a
             * stack-switching trampoline `sl_x_<name>` that runs on the OS
             * worker stack via sl_rt_extern_call. Direct calls, function
             * values, and `spawn` wrappers all target `sl_x_<name>`. A
             * blocking one is `sl_xk_<name>`, through sl_rt_blocking_call. */
            const char *xsym = extern_sym(sig);
            const char *xraw = extern_part(sig, "raw");
            const char *xbody = extern_part(sig, "b");
            const char *xargs = extern_part(sig, "a");
            const char *via = sig->is_blocking ? "sl_rt_blocking_call"
                                               : "sl_rt_extern_call";
            StrBuf formal, forward;
            sb_init(&formal);
            sb_init(&forward);
            if (sig->nparams == 0) {
                sb_append(&params, "void");
                sb_append(&formal, "void");
            } else {
                for (int m = 0; m < sig->nparams; m++) {
                    const char *ct = ctype_of(cg, sig->param_slang[m]);
                    if (m) {
                        sb_append(&params, ", ");
                        sb_append(&formal, ", ");
                        sb_append(&forward, ", ");
                    }
                    sb_append(&params, ct);
                    sb_append(&formal, ct);
                    sb_putc(&formal, ' ');
                    sb_append(&formal, xasprintf("_a%d", m));
                    sb_append(&forward, xasprintf("_a->a%d", m));
                }
            }
            const char *ret_c = sig->ret_slang
                                    ? ctype_of(cg, sig->ret_slang)
                                    : "void";
            /* A returned C string stays C's: a static or thread-local
             * buffer the next call overwrites, memory another call frees,
             * or a pointer into an argument that is released after this
             * one. So it is copied, and copied on the worker's stack
             * inside sl_rt_extern_call's preempt bracket: past that the
             * task may be on another thread, with another thread's
             * buffer. NULL is checked back on the task's own stack, which
             * a panic can unwind. */
            int ret_opt_str = extern_ret_is_opt_str(sig->ret_slang);
            int ret_str = ret_opt_str || (sig->ret_slang && is_str(sig->ret_slang));
            const char *raw_c = ret_str ? ctype_of(cg, "str") : ret_c;
            if (cg->split_emit_mode == 3) {
                StrBuf *prev = cg_use_hdr(cg);
                emit_line(cg, "extern %s %s(%s);", ret_c, xsym,
                          params.data);
                cg->out = prev;
            }
            emit_line(cg, "extern %s %s(%s) __asm__(SL_X_SYM(\"%s\"));",
                      raw_c, xraw, params.data, f->name);
            const char *xvis = cg->split_emit_mode == 3
                                   ? ""
                                   : "static __attribute__((unused)) ";
            if (sig->nparams == 0 && !sig->ret_slang) {
                emit_line(cg,
                          "static __attribute__((unused)) void %s(void "
                          "*_p) {",
                          xbody);
                cg->indent++;
                emit_line(cg, "(void)_p;");
                emit_line(cg, "%s();", xraw);
                cg->indent--;
                emit_line(cg, "}");
                emit_line(cg, "%svoid %s(void) {", xvis, xsym);
                cg->indent++;
                emit_line(cg, "%s(%s, NULL);", via, xbody);
                cg->indent--;
                emit_line(cg, "}");
            } else {
                emit_line(cg, "typedef struct {");
                cg->indent++;
                for (int m = 0; m < sig->nparams; m++) {
                    emit_line(cg, "%s a%d;",
                              ctype_of(cg, sig->param_slang[m]), m);
                }
                if (sig->ret_slang)
                    emit_line(cg, "%s ret;", raw_c);
                cg->indent--;
                emit_line(cg, "} %s;", xargs);
                emit_line(cg,
                          "static __attribute__((unused)) void %s(void "
                          "*_p) {",
                          xbody);
                cg->indent++;
                emit_line(cg, "%s *_a = (%s *)_p;", xargs, xargs);
                if (sig->ret_slang)
                    emit_line(cg, "_a->ret = %s(%s);", xraw,
                              forward.data);
                else
                    emit_line(cg, "%s(%s);", xraw, forward.data);
                if (ret_str)
                    emit_line(cg, "if (_a->ret) _a->ret = sl_strdup(_a->ret);");
                cg->indent--;
                emit_line(cg, "}");
                emit_line(cg, "%s%s %s(%s) {", xvis, ret_c, xsym,
                          formal.data);
                cg->indent++;
                emit_line(cg, "%s _a;", xargs);
                for (int m = 0; m < sig->nparams; m++)
                    emit_line(cg, "_a.a%d = _a%d;", m, m);
                emit_line(cg, "%s(%s, &_a);", via, xbody);
                if (ret_opt_str)
                    emit_line(cg, "return (%s){ .has = _a.ret != NULL, .v = _a.ret };",
                              ret_c);
                else if (sig->ret_slang) {
                    if (ret_str)
                        emit_line(cg, "if (!_a.ret) sl_rt_panic(\"extern fn '%s' returned NULL for a str; declare it '-> opt[str]'\", %s);",
                                  f->name,
                                  src_loc_literal(f->file ? f->file : fc.pkg->name,
                                                  f->line));
                    emit_line(cg, "return _a.ret;");
                }
                cg->indent--;
                emit_line(cg, "}");
            }
            any = 1;
            continue;
        }
        if (f->nparams == 0) {
            sb_append(&params, "void");
        } else {
            for (int m = 0; m < f->nparams; m++) {
                if (m)
                    sb_append(&params, ", ");
                sb_append(&params, ctype_of(cg, sig->param_slang[m]));
                sb_putc(&params, ' ');
                sb_append(&params, sanitize_ident(f->params[m]));
            }
        }
        StrBuf *prev = cg_use_hdr(cg);
        emit_line(cg, cg->split_emit_mode == 3 ? "extern %s %s(%s);"
                                               : "static %s %s(%s);",
                  sig->ret_slang ? ctype_of(cg, sig->ret_slang) : "void",
                  mangle_sig(sig), params.data);
        cg->out = prev;
        any = 1;
    }
    free(seen_ext);
    if (any)
        emit_line(cg, "");
}

/* ---- frame guards (see sl_rt_stack_reserve in runtime/sl_core.c) ------ */

static const char **fg_syms;
static int *fg_frames;
static int fg_n;
static CGCache fg_map;

void codegen_set_frame_guards(const char *const *symbols, const int *frames,
                              int n) {
    cg_cache_clear_one(&fg_map);
    fg_syms = (const char **)xmalloc(sizeof(char *) * (size_t)(n ? n : 1));
    fg_frames = (int *)xmalloc(sizeof(int) * (size_t)(n ? n : 1));
    for (int i = 0; i < n; i++) {
        fg_syms[i] = xstrdup(symbols[i]);
        fg_frames[i] = frames[i];
        cg_cache_put(&fg_map, fg_syms[i], (void *)(uintptr_t)(i + 1));
    }
    fg_n = n;
}

/* The measured frame of `sym`, or 0 when it is not guarded. */
static int frame_guard_of(const char *sym) {
    void *hit = cg_cache_get(&fg_map, sym);
    return hit ? fg_frames[(size_t)((uintptr_t)hit - 1)] : 0;
}

static const char **emitted_syms;
static int emitted_n, emitted_cap;
static CGCache emitted_sym_map;

static void note_emitted_symbol(const char *sym) {
    if (cg_cache_get(&emitted_sym_map, sym))
        return;
    if (emitted_n == emitted_cap) {
        emitted_cap = emitted_cap ? emitted_cap * 2 : 64;
        emitted_syms = (const char **)xrealloc(
            emitted_syms, sizeof(char *) * (size_t)emitted_cap);
    }
    char *dup = xstrdup(sym);
    emitted_syms[emitted_n++] = dup;
    cg_cache_put(&emitted_sym_map, dup, (void *)(uintptr_t)1);
}

const char *const *codegen_function_symbols(int *n) {
    *n = emitted_n;
    return emitted_syms;
}

/* A generated function that can take a frame guard, like a slang function:
 * the codecs (json, pg rows, inspect) emit theirs through these. Their
 * frames grow with the type: a json decoder for a 200-field struct needed
 * more than the 2 KB a checkpoint leaves free, at -O3, and the task died with
 * SIGBUS in its guard page; at -O0 a 120-field one is 15 KB. They are C, not
 * slang, so nothing guarded them. Called by the generated code, never by a
 * slang caller's frame-guard wrapper, and not nested: one is open at a time.
 * `params` is the C parameter list, `args` the same names as call arguments
 * (both "void"/"" for none), `ret` the C return type. */
static const char *gw_ret, *gw_name, *gw_params, *gw_args;
static int gw_guard;

void emit_guardable_open(CG *cg, const char *ret, const char *name,
                         const char *params, const char *args) {
    note_emitted_symbol(name);
    gw_guard = frame_guard_of(name);
    gw_ret = ret;
    gw_name = name;
    gw_params = params;
    gw_args = args;
    const char *vis = cg->split_emit_mode == 3 ? "" : "static ";
    if (gw_guard)
        emit_line(cg, "static __attribute__((noinline)) %s %s__body(%s) {", ret,
                  name, params);
    else
        emit_line(cg, "%s%s %s(%s) {", vis, ret, name, params);
}

/* The closing brace (at the caller's indent, already back to the function's
 * level) and, for a guarded function, its wrapper. */
void emit_guardable_close(CG *cg) {
    emit_line(cg, "}");
    emit_line(cg, "");
    if (!gw_guard)
        return;
    emit_line(cg, "%s%s %s(%s) {", cg->split_emit_mode == 3 ? "" : "static ",
              gw_ret, gw_name, gw_params);
    emit_line(cg, "    sl_rt_stack_reserve(%d);", gw_guard);
    emit_line(cg, "    %s%s__body(%s);", strcmp(gw_ret, "void") ? "return " : "",
              gw_name, gw_args);
    emit_line(cg, "}");
    emit_line(cg, "");
    gw_guard = 0;
}

static void out_insert_at(CG *cg, size_t at, const char *text) {
    size_t len = strlen(text);
    StrBuf nb;
    sb_init(&nb);
    sb_append_n(&nb, cg->out->data, at);
    sb_append_n(&nb, text, len);
    sb_append(&nb, cg->out->data + at);
    free(cg->out->data);
    *cg->out = nb;
}

/* The function just generated from `at`: declare its panic-unwind frame
 * there if uw_register gave it any slot, and turn each UW_LEAVE_MARK into
 * the unlink a return makes -- or drop the marks if it has no frame. */
static void uw_finish_fn(CG *cg, size_t at) {
    int on = cg->uw_on && cg->uw_max > 0;
    const char *leave = on ? "if (_sl_uw.on) _sl_self->uw_top = _sl_uw.prev;" : "";
    StrBuf nb;
    sb_init(&nb);
    sb_append_n(&nb, cg->out->data, at);
    if (on)
        sb_append(&nb, xasprintf("    sl_uw_slot _sl_uws[%d]; "
                                 "sl_uw_frame _sl_uw = { NULL, _sl_uws, 0, 0 };\n",
                                 cg->uw_max));
    const char *src = cg->out->data + at;
    const char *mark = UW_LEAVE_MARK;
    size_t ml = strlen(mark);
    for (;;) {
        const char *hit = strstr(src, mark);
        if (!hit) {
            sb_append(&nb, src);
            break;
        }
        sb_append_n(&nb, src, (size_t)(hit - src));
        sb_append(&nb, leave);
        src = hit + ml;
    }
    free(cg->out->data);
    *cg->out = nb;
    cg->uw_on = 0;
    cg->uw_max = 0;
}

void gen_function(CG *cg, Package *p, FuncDecl *f) {
    FuncSig *sig = sig_of_decl(cg, f);

    var_scope_reset(cg);
    var_scope_push(cg);
    cg->in_function = 1;
    cg->cur_ret = sig->ret_slang;
    cg->cur_pkg = p->name;
    cg->cur_func = f->name;
    cg->cur_sig = sig;
    cg->in_leaf_fn = sig->leaf;

    for (int j = 0; j < f->nparams; j++) {
        var_redecl_check(cg, f->params[j], f->line);
        var_push(cg, f->params[j], sig->param_slang[j]);
    }

    StrBuf params;
    sb_init(&params);
    if (f->nparams == 0) {
        sb_append(&params, "void");
    } else {
        for (int j = 0; j < f->nparams; j++) {
            if (j)
                sb_append(&params, ", ");
            sb_append(&params, ctype_of(cg, sig->param_slang[j]));
            sb_putc(&params, ' ');
            sb_append(&params, sanitize_ident(f->params[j]));
        }
    }

    const char *sym = mangle_sig(sig);
    note_emitted_symbol(sym);
    int guard = frame_guard_of(sym);
    const char *rett = sig->ret_slang ? ctype_of(cg, sig->ret_slang) : "void";
    const char *vis = cg->split_emit_mode == 3 ? "" : "static ";
    size_t fn_at = cg->out->len;
    if (guard)
        /* The body keeps its own frame; a wrapper of the original name goes
         * in front of it, so every caller (direct, spawned, through a
         * function value) reaches the guard. noinline keeps the body's frame
         * out of its callers, which is what the wrapper is protecting. */
        emit_line(cg, "%s__attribute__((noinline)) %s %s__body(%s) {",
                  vis, rett, sym, params.data);
    else
        emit_line(cg, "%s%s %s(%s) {", vis, rett, sym, params.data);
    /* The call's task, resolved by its first use (SL_SELF, sl_core.c). */
    emit_line(cg, "    sl_task *_sl_self = NULL; (void)_sl_self;");
    /* a no-op but under ASan and TSan: see SL_STACK_ENTRY_CHECK */
    if (!sig->leaf)
        emit_line(cg, "    SL_STACK_ENTRY_CHECK();");
    /* the panic-unwind frame, declared here once the body shows it needs
       one (uw_register) */
    size_t uw_at = cg->out->len;
    cg->uw_on = 1;
    cg->uw_max = 0;
    cg->uw_tmp_top = 0;
    /* Its defers, which a panic runs from slot 0 (defer_uw_fn_decls):
       every other slot starts at 1. */
    cg->fn_ndefers = 0;
    cg->in_defer_cleanup = 0;
    defer_collect_fn_defers(cg, f->body);
    cg->uw_defer = cg->fn_ndefers > 0;
    if (cg->uw_defer) {
        cg->uw_tmp_top = 1;
        cg->uw_max = 1;
    }
    /* A parameter is borrowed from the caller. One the body changes
       (buf = buf + b"x") holds, after that, a value nothing else owns:
       it takes its own reference on entry and is an owned local from then
       on, released when replaced and on the way out. Before, every such
       reassignment leaked (redis.encode: 2 blocks a command). */
    if (f->body) {
        for (int j = 0; j < f->nparams; j++) {
            const char *pt = sig->param_slang[j];
            if (!hold_binding_changed(cg, f->params[j], pt, f->body,
                                      NULL))
                continue;
            int managed = type_is_rc_managed(cg, pt);
            VarSym *pv = var_find(cg, f->params[j]);
            if (!pv)
                continue;
            pv->rc_owned = managed ? 1 : 4;
            uw_register(cg, pv);
            emit_line(cg, "    %s", rc_val_op_str(cg, sanitize_ident(f->params[j]), pt, 3));
        }
    }
    if (sig->has_arena_allocs) {
        int am = cg->tmp_id++;
        cg->cur_fn_arena_mark = am;
        emit_line(cg, "    sl_t2_arena_mark _sl_am%d = sl_t2_arena_save(sl_task_arena());", am);
    } else {
        cg->cur_fn_arena_mark = -1;
    }
    for (int j = 0; j < f->nparams; j++) {
        emit_drop_flag(cg, f->params[j]);
        uw_register_drop(cg, f->params[j]);
    }
    size_t body_at = cg->out->len;
    gen_fn_body(cg, f->body);
    emit_scope_drops(cg, 0);
    uw_leave(cg);
    if (cg->cur_fn_arena_mark >= 0) {
        emit_line(cg, "    sl_t2_arena_rewind_fast(sl_task_arena(), _sl_am%d);",
                  cg->cur_fn_arena_mark);
    }
    cg->cur_fn_arena_mark = -1;
    char *dfs_def = NULL;
    if (cg->uw_defer)
        dfs_def = defer_uw_fn_decls(cg, uw_at, sym);
    else
        defer_emit_fn_decls_at(cg, body_at);
    uw_finish_fn(cg, uw_at);
    /* A leaf body promises its callers no checkpoint: no stack growth,
     * no yield. Fail the compile if one appears, whichever emitter put it
     * there. */
    if (cg->dry_done && sig->leaf && cg->out->len > body_at &&
        (strstr(cg->out->data + body_at, "sl_rt_checkpoint") ||
         strstr(cg->out->data + body_at, "sl_rt_poll")))
        cg_error(f->line,
                 "internal error: leaf function '%s' emitted a checkpoint",
                 f->name);
    emit_line(cg, "}");
    emit_line(cg, "");
    if (guard) {
        StrBuf args;
        sb_init(&args);
        for (int j = 0; j < f->nparams; j++) {
            if (j)
                sb_append(&args, ", ");
            sb_append(&args, sanitize_ident(f->params[j]));
        }
        emit_line(cg, "%s%s %s(%s) {", cg->split_emit_mode == 3 ? "" : "static ",
                  rett, sym, params.data);
        emit_line(cg, "    sl_rt_stack_reserve(%d);", guard);
        emit_line(cg, "    %s%s__body(%s);", sig->ret_slang ? "return " : "",
                  sym, args.data);
        emit_line(cg, "}");
        emit_line(cg, "");
        free(args.data);
    }
    free(params.data);
    if (cg->uw_defer) {
        defer_uw_emit_runner(cg, sym);
        if (!cg->dry_skip_emit)
            out_insert_at(cg, fn_at, dfs_def);
    }
    free(dfs_def);
    cg->uw_defer = 0;

    cg->in_function = 0;
    cg->in_leaf_fn = 0;
    cg->cur_ret = NULL;
    cg->cur_func = NULL;
    cg->cur_sig = NULL;
    cg->fn_ndefers = 0;
    cg->in_defer_cleanup = 0;
}

/* Generate the complete translation unit into cg->out. */
/* What a function being generated leaves behind when cg_error unwinds out
 * of it: put back what the next function expects to start from. */
static void cg_reset_after_error(CG *cg, int indent) {
    cg->indent = indent;
    cg->expect = NULL;
    cg->in_function = 0;
    cg->in_leaf_fn = 0;
    cg->uw_on = 0;
    cg->uw_max = 0;
    cg->uw_tmp_top = 0;
    cg->uw_defer = 0;
    cg->loop_depth = 0;
    cg->break_len = 0;
    cg->switch_depth = 0;
    cg->fn_ndefers = 0;
    cg->in_defer_cleanup = 0;
    var_scope_reset(cg);
}

/* In the dry run, a mistake in one function is reported and the next one
 * is still checked (cg_error longjmps back here), so one compile lists
 * every function's first error rather than only the program's first. The
 * real run only happens once the dry run found nothing. */
static void gen_function_checked(CG *cg, Package *p, FuncDecl *f) {
    if (!cg->collect_errors) {
        gen_function(cg, p, f);
        return;
    }
    jmp_buf jb;
    int indent = cg->indent;
    if (setjmp(jb) == 0) {
        cg_recover_arm(&jb);
        gen_function(cg, p, f);
        cg_recover_arm(NULL);
    } else {
        cg_reset_after_error(cg, indent);
    }
}

static void gen_main_body_checked(CG *cg, Block *body) {
    if (!cg->collect_errors) {
        gen_block(cg, body);
        return;
    }
    jmp_buf jb;
    int indent = cg->indent;
    if (setjmp(jb) == 0) {
        cg_recover_arm(&jb);
        gen_block(cg, body);
        cg_recover_arm(NULL);
    } else {
        cg_reset_after_error(cg, indent);
    }
}


/* One instance body's C, credited to its template: the instance's note
 * ("zokor.rows_as[pkg.Row]", "zokor.Router[app.S].websocket") with each
 * bracketed argument list replaced by "[..]" and a trailing one dropped,
 * so every instance of one template lands on one row. */
static void note_inst_cost(CG *cg, const char *note, size_t bytes) {
    StrBuf t;
    sb_init(&t);
    const char *p = note ? note : "?";
    while (*p) {
        if (*p != '[') {
            sb_append_n(&t, p++, 1);
            continue;
        }
        int depth = 0;
        do {
            depth += *p == '[';
            depth -= *p == ']';
            p++;
        } while (*p && depth > 0);
        if (*p)
            sb_append(&t, "[..]");
    }
    cg->inst_c_bytes += bytes;
    for (int i = 0; i < cg->ninst_costs; i++) {
        if (!strcmp(cg->inst_costs[i].tmpl, t.data)) {
            cg->inst_costs[i].count++;
            cg->inst_costs[i].bytes += bytes;
            return;
        }
    }
    if (cg->ninst_costs == cg->inst_costs_cap) {
        cg->inst_costs_cap = cg->inst_costs_cap ? cg->inst_costs_cap * 2 : 16;
        cg->inst_costs = xrealloc(cg->inst_costs, sizeof(*cg->inst_costs) *
                                                      (size_t)cg->inst_costs_cap);
    }
    cg->inst_costs[cg->ninst_costs].tmpl = t.data;
    cg->inst_costs[cg->ninst_costs].count = 1;
    cg->inst_costs[cg->ninst_costs].bytes = bytes;
    cg->ninst_costs++;
}

/* "512 bytes", "37 KB", "2405 KB": bytes until KB says something */
static char *inst_size(size_t bytes) {
    return bytes < 10 * 1024 ? xasprintf("%zu bytes", bytes)
                             : xasprintf("%zu KB", bytes / 1024);
}

static int inst_cost_cmp(const void *a, const void *b) {
    size_t x = ((const struct InstCost *)a)->bytes;
    size_t y = ((const struct InstCost *)b)->bytes;
    return (x < y) - (x > y);
}

static size_t dev_units_total_bytes(const DevUnits *du) {
    if (!du)
        return 0;
    size_t total = 0;
    for (int i = 0; i < du->nunits; i++)
        total += du->units[i].len;
    return total;
}

/* The program's types and functions, told to the runtime before it starts. */
static void emit_register_program(CG *cg) {
    emit_line(cg, "    sl_rt_register_thread();");
    emit_line(cg, "    sl_rc_set_empty_bytes(&sl_bytes_empty);");
    emit_line(cg, "    sl_rc_register_types(sl_tritier_type_table, %d);",
              cg->structs.count + 7);
    emit_elem_ops_register(cg);
    if (!cg->collect_errors) {
        emit_line(cg, "    sl_prof_syms = sl_rt_fn_syms;");
        emit_line(cg,
                  "    sl_prof_nsyms = sizeof(sl_rt_fn_syms) / "
                  "sizeof(sl_rt_fn_syms[0]);");
    }
}

/* A library's main(): the first call into it runs this, and no task of its
 * own follows (sl_lib_enter, runtime/sl_callback.c). */
static void emit_lib_boot(CG *cg) {
    emit_line(cg, "static void sl_lib_boot(void) {");
    emit_layout_check(cg);
    emit_register_program(cg);
    emit_line(cg, "    sl_pool_start();");
    if (want_pkg(cg, "time"))
        emit_line(cg, "    sl_time_start();");
    if (needs_reactor(cg))
        emit_line(cg, "    sl_reactor_start();");
    emit_line(cg, "}");
}

static void emit_program_body_and_main(CG *cg, Package *pkgs, int npkgs,
                                       int main_index) {
    cg->prog_c_start = (cg->split_emit_mode == 3 && cg->dev_units)
                           ? dev_units_total_bytes(cg->dev_units)
                           : cg->out->len;
    if (cg->split_emit_mode == 3 && cg->dev_units)
        dev_unit_maybe_flush(cg, cg->dev_unit_pkg_min);
    emit_globals(cg, pkgs, npkgs, main_index);

    gen_prototypes(cg, pkgs, npkgs);
    emit_callbacks(cg);
    emit_exports(cg);

    emit_spawn_trampolines(cg);

    if (cg->split_emit_mode == 3 && cg->dev_units)
        dev_unit_maybe_flush(cg, cg->dev_unit_target);

    {
        FuncCursor fc;
        func_cursor_init(&fc);
        Package *prev_pkg = NULL;
        while (func_cursor_next(cg, pkgs, npkgs, &fc, 0)) {
            if (cg->split_emit_mode == 3 && cg->dev_units) {
                if (cg->out->len >= cg->dev_unit_target ||
                    (prev_pkg && fc.pkg != prev_pkg &&
                     cg->out->len >= cg->dev_unit_pkg_min))
                    dev_unit_flush(cg);
                prev_pkg = fc.pkg;
            }
            size_t before = cg->out->len;
            gen_function_checked(cg, fc.pkg, fc.fn);
            if (fc.tenv && cg->insts_frozen && fc.i_inst > 0)
                note_inst_cost(cg, cg->finsts.items[fc.i_inst - 1]->note,
                               cg->out->len - before);
        }
    }

    if (cg->split_emit_mode == 3 && cg->dev_units &&
        (cg->dev_units->nunits > 1 || cg->out->len >= 96u * 1024u))
        dev_unit_flush(cg);

    /* top-level statements of the main package become sl_main_task_entry,
     * run on its own task-owned stack (sl_task_stack_init,
     * sl_sched.c) instead of directly on main()'s OS-provided one --
     * this is what gives a checkpoint's stack-growth check something
     * safe to relocate. cg->in_function is deliberately left at 0 here,
     * not set to 1 the way a real gen_function call would: top-level
     * `return` must stay a hard compile error (ST_RETURN's own check,
     * stmt.c), exactly as before this wrapper existed. */
    int insts_before_main = cg->finsts.count;
    var_scope_reset(cg);
    var_scope_push(cg);
    cg->cur_pkg = pkgs[main_index].name;
    note_emitted_symbol("sl_main_task_entry");
    int main_guard = frame_guard_of("sl_main_task_entry");
    emit_line(cg, main_guard
                      ? "static __attribute__((noinline)) void "
                        "sl_main_task_entry__body(void *_sl_unused_arg) {"
                      : "static void sl_main_task_entry(void *_sl_unused_arg) {");
    emit_line(cg, "    (void)_sl_unused_arg;");
    emit_line(cg, "    sl_task *_sl_self = NULL; (void)_sl_self;");
    cg->cur_fn_arena_mark = -1;
    gen_main_body_checked(cg, program_body(&pkgs[main_index]));
    emit_scope_drops(cg, 0);
    if (g_mem_verify) {
        emit_line(cg, "    sl_rt_verify_wait(2000000000LL);");
        emit_line(cg, "    sl_t2_arena_destroy(sl_task_arena());");
        emit_line(cg, "    sl_orc_shutdown_thread();");
        emit_line(cg, "    sl_rc_flush_tcache();");
        emit_line(cg, "    if (sl_rt_mem_verify_exit()) exit(1);");
    }
    emit_line(cg, "    exit(0); /* main()'s own sl_ctx_switch never returns */");
    emit_line(cg, "}");
    emit_line(cg, "");

    /* An instance first reached from a TOP-LEVEL call is made after the
     * body loop above has already finished, so its own body is walked
     * here instead. The dry run has to reach it: whatever that body
     * discovers -- a spawn shape, an opt/result instantiation, another
     * instance -- has to be on file before the real run emits the
     * declarations for it, and the real run emits them before it
     * generates any body at all.
     *
     * Only in the dry run. `insts_frozen` is set between the two, and by
     * the real run these bodies are in the main loop's own range, where
     * generating them a second time here would define them twice. The
     * cursor re-reads the instance count, so an instance discovered by
     * one of these bodies is walked by the same loop. */
    if (!cg->insts_frozen) {
        FuncCursor fc;
        func_cursor_init(&fc);
        fc.i_pkg = npkgs; /* skip declared functions: instances only */
        fc.i_inst = insts_before_main;
        while (func_cursor_next(cg, pkgs, npkgs, &fc, 0))
            gen_function_checked(cg, fc.pkg, fc.fn);
    }
    if (main_guard) {
        /* The main task starts on the initial 8KB stack, so a large
         * top-level body needs the same entry guard as any function. */
        emit_line(cg, "static void sl_main_task_entry(void *_sl_unused_arg) {");
        emit_line(cg, "    sl_rt_stack_reserve(%d);", main_guard);
        emit_line(cg, "    sl_main_task_entry__body(_sl_unused_arg);");
        emit_line(cg, "}");
        emit_line(cg, "");
    }
    if (!cg->collect_errors) {
        if (cg->split_emit_mode == 3) {
            FuncCursor gfc;
            func_cursor_init(&gfc);
            while (func_cursor_next(cg, pkgs, npkgs, &gfc, 0)) {
                if (gfc.pkg && !strncmp(gfc.pkg->name, "slangtest_", 10))
                    continue;
                FuncSig *gsig = gfc.sig;
                const char *gsym = mangle_sig(gsig);
                if (frame_guard_of(gsym) <= 0)
                    continue;
                StrBuf gparams;
                sb_init(&gparams);
                if (gsig->nparams == 0) {
                    sb_append(&gparams, "void");
                } else {
                    for (int m = 0; m < gsig->nparams; m++) {
                        if (m)
                            sb_append(&gparams, ", ");
                        sb_append(&gparams,
                                  ctype_of(cg, gsig->param_slang[m]));
                    }
                }
                emit_line(cg, "extern %s %s__body(%s);",
                          gsig->ret_slang ? ctype_of(cg, gsig->ret_slang)
                                          : "void",
                          gsym, gparams.data);
                free(gparams.data);
            }
        }
        emit_line(cg, "static const sl_fn_sym sl_rt_fn_syms[] = {");
        emit_line(cg, "    { (sl_fn_ptr)sl_main_task_entry, \"main\", \"main\" },");
        if (main_guard)
            emit_line(cg,
                      "    { (sl_fn_ptr)sl_main_task_entry__body, \"main\", "
                      "\"main\" },");
        FuncCursor fc;
        func_cursor_init(&fc);
        while (func_cursor_next(cg, pkgs, npkgs, &fc, 0)) {
            if (fc.pkg && !strncmp(fc.pkg->name, "slangtest_", 10))
                continue;
            FuncSig *sig = fc.sig;
            FuncDecl *f = fc.fn;
            const char *sym = mangle_sig(sig);
            const char *disp = f->name;
            if (sig->inst_key && sig->inst_key[0])
                disp = sig->inst_key;
            else if (sig->method_of && sig->method_of[0])
                disp = xasprintf("%s.%s", sig->method_of, f->name);
            else if (fc.pkg && strcmp(fc.pkg->name, pkgs[main_index].name) != 0)
                disp = xasprintf("%s.%s", fc.pkg->name, f->name);
            char *name_lit = c_string_literal(disp);
            char *loc_lit = src_loc_literal(f->file ? f->file : fc.pkg->name,
                                            f->line);
            if (frame_guard_of(sym) > 0)
                emit_line(cg, "    { (sl_fn_ptr)%s__body, %s, %s },",
                          sym, name_lit, loc_lit);
            emit_line(cg, "    { (sl_fn_ptr)%s, %s, %s },",
                      sym, name_lit, loc_lit);
        }
        emit_line(cg, "};");
        emit_line(cg, "");
    }
    emit_elem_ops_decl(cg);
    if (codegen_lib()) {
        emit_lib_boot(cg);
        emit_elem_ops_table(cg);
        return;
    }
    emit_line(cg, "int main(int argc, char **argv) {");
    emit_layout_check(cg);
    if (want_pkg(cg, "proc")) {
        emit_line(cg, "    sl_proc_argc = argc;");
        emit_line(cg, "    sl_proc_argv = argv;");
    } else {
        emit_line(cg, "    (void)argc;");
        emit_line(cg, "    (void)argv;");
    }
    /* Opt in by use: only a program that asks proc.shutdown_requested()
     * anywhere (its own code or a package it imports, e.g. a framework's
     * serve loop) takes over SIGINT/SIGTERM. Keying this on importing
     * `proc` made the signals a flag in every program that imported it
     * for anything -- proc.getenv, say -- and a program that never
     * polled the flag could not be stopped: Ctrl-C and `kill` did
     * nothing, and a server's accept loop spun on the interrupted accept.
     * Everything else keeps the default action, as a Go program does
     * without signal.Notify. main() is emitted after every function
     * body, so want_shutdown is final here. */
    if (cg->want_shutdown) {
        /* Tier 11 sixth slice: block SIGTERM/SIGINT exactly ONCE, here,
         * before any other thread is ever created -- every subsequently-
         * created thread (pool workers, the timer thread, the reactor
         * thread, the dedicated signal thread itself) inherits the
         * blocked mask automatically via normal pthread_create
         * semantics. Replaces the old per-subsystem block_signals
         * parameter dance entirely: that design deliberately left
         * exactly one OS thread (this one, main's original) unblocked
         * and relied on a blocking net.accept() call getting EINTR on
         * that specific thread -- correct only as long as main's own
         * task could never migrate to a different OS thread, which
         * stopped being true once chan/time.sleep parking made that
         * migration possible. Now every thread blocks these signals,
         * including this one, and exactly one dedicated thread
         * (sl_proc_install_signal_handlers below) owns delivery via
         * sigwait(), decoupled from which thread happens to be running
         * which task at any given moment. */
        emit_line(cg, "    sigset_t sl_rt_sigmask;");
        emit_line(cg, "    sigemptyset(&sl_rt_sigmask);");
        emit_line(cg, "    sigaddset(&sl_rt_sigmask, SIGTERM);");
        emit_line(cg, "    sigaddset(&sl_rt_sigmask, SIGINT);");
        emit_line(cg, "    pthread_sigmask(SIG_BLOCK, &sl_rt_sigmask, NULL);");
    }
    emit_register_program(cg);
    /* Pool must exist before anything can be submitted to it, and
     * nothing is submitted before user code (which might 'spawn')
     * starts running below. */
    emit_line(cg, "    sl_pool_start();");
    /* Tier 11 fifth slice: the timer thread, gated on 'time' being
     * imported at all -- sl_time_start (pkg_time/runtime.c, TIME_RUNTIME)
     * is only ever DEFINED when want_pkg(cg,"time") is true
     * (emit_native_runtime); this needs its own fresh gate here, not
     * emit_native_runtime's own local, which has no scope reaching this
     * function. */
    if (want_pkg(cg, "time"))
        emit_line(cg, "    sl_time_start();");
    /* Tier 11 sixth slice: the reactor, same gating reasoning as the
     * timer thread just above -- must start BEFORE
     * sl_proc_install_signal_handlers() below, so sl_rt_shutdown_hook
     * (sl_core.c) is guaranteed set before the signal thread could
     * ever consume a signal and try to call through it. */
    if (needs_reactor(cg))
        emit_line(cg, "    sl_reactor_start();");
    if (cg->want_shutdown)
        emit_line(cg, "    sl_proc_install_signal_handlers();");
    /* Tier 11 fourth slice: main's own task is heap-allocated exactly
     * the way sl_task_submit already allocates every spawned task's
     * struct, instead of repurposing sl_rt_task_storage (the per-thread
     * idle placeholder sl_rt_register_thread just pointed
     * sl_rt_current_task at) in place. Once chan_send/chan_recv can
     * park, main's own task can become a real, externally-linked
     * object (reachable from a channel's own wait list and the global
     * parked-task registry) -- reusing sl_rt_task_storage for that
     * would let it alias the SAME memory this (or any other) thread's
     * idle-between-tasks placeholder also uses, once main's task is
     * resumed on a different worker while this thread falls back to
     * being idle. Heap-allocating keeps sl_rt_task_storage a uniformly
     * private, never-externally-referenced idle placeholder for every
     * thread, main's included -- no special case. */
    emit_line(cg, "    sl_task *sl_rt_main_task = (sl_task *)malloc(sizeof(sl_task));");
    emit_line(cg, "    if (!sl_rt_main_task) {");
    emit_line(cg, "        fprintf(stderr, \"slang: out of memory allocating main task\\n\");");
    emit_line(cg, "        exit(1);");
    emit_line(cg, "    }");
    emit_line(cg, "    memset(sl_rt_main_task, 0, sizeof(*sl_rt_main_task));");
    emit_line(cg, "    sl_rt_main_task->is_main = 1;");
    emit_line(cg, "    sl_rt_main_task->spawn_at = \"main\";");
    emit_line(cg, "    SL_RT_TLS_SET_CUR(sl_rt_main_task);");
    emit_line(cg, "    sl_task_stack_init(sl_rt_main_task, sl_main_task_entry, NULL);");
    /* Tier 11 seventh slice: same run_start_ns reset sl_worker_run_loop
     * gives every OTHER dispatch (sl_pool.c) -- this is the one
     * switch-in that bypasses that loop, so it needs its own copy.
     * Without it, main's very first loop back-edge would compare
     * against 0 (the memset'd default) instead of a real timestamp. */
    emit_line(cg, "    sl_pool_slot_occupy(SL_POOL_MAIN_SLOT, sl_rt_main_task);");
    emit_line(cg, "    SL_SWITCH_TO_TASK(sl_rt_main_task);");
    emit_line(cg, "    sl_rt_main_task->run_start_ns = sl_rt_monotonic_ns();");
    emit_line(cg, "    sl_ctx_switch(&sl_rt_native_rsp, sl_rt_main_task->rsp);");
    emit_line(cg, "    SL_ASAN_NATIVE_RESUMED(sl_rt_main_task);");
    /* Only reached if main's own task PARKED -- a normal finish calls
     * exit(0) directly from sl_main_task_entry and never switches back
     * at all. Falls into the SAME shared post-switch dispatch the real
     * pool workers use (sl_worker_after_switch/sl_worker_run_loop,
     * sl_pool.c): from here on this OS thread simply joins the
     * pool, indistinguishable from any other worker -- safe because the
     * only way the process ever legitimately exits is a direct exit()
     * call from somewhere, regardless of which thread is inside
     * sl_worker_run_loop at that moment. */
    emit_line(cg, "    sl_pool_slot_vacate(SL_POOL_MAIN_SLOT, sl_rt_main_task);");
    /* Tier 11 eighth slice: -1, not a real sl_pool_slots index -- this
     * is main's own original OS thread, not one of sl_pool_workers[],
     * and the async-preemption ticker's own scope note excludes it
     * (only real pool workers are ever preemption targets in v1). See
     * sl_worker_run_loop's own comment (sl_pool.c). */
    emit_line(cg, "    sl_worker_run_loop(-1);");
    emit_line(cg, "    return 0; /* unreachable: sl_worker_run_loop only returns on shutdown */");
    emit_line(cg, "}");
    emit_elem_ops_table(cg);
}

void gen_whole_program(CG *cg, Package *pkgs, int npkgs, int main_index) {
    emit_prelude(cg);

    force_native_result_types(cg);
    emit_opt_res_forward_decls(cg);
    emit_struct_fwd_decls(cg);
    emit_enum_fwd_decls(cg);
    emit_fn_types(cg); /* between the struct names and the struct bodies */
    emit_struct_and_value_res_types(cg);
    emit_tritier_type_table(cg);
    emit_enum_tables(cg);

    emit_opt_res_types(cg);

    emit_native_runtime(cg);

    emit_json_runtime(cg);
    emit_json_codecs(cg);
    emit_pg_rows_codecs(cg);

    emit_inspect_runtime(cg);
    emit_inspect_codecs(cg);

    emit_program_body_and_main(cg, pkgs, npkgs, main_index);
}

static int line_has_marker(const char *line, size_t len, const char *marker) {
    size_t mlen = strlen(marker);
    while (len > 0 && (*line == ' ' || *line == '\t')) {
        line++;
        len--;
    }
    while (len > 0 &&
           (line[len - 1] == '\r' || line[len - 1] == ' ' || line[len - 1] == '\t'))
        len--;
    return len == mlen && memcmp(line, marker, mlen) == 0;
}

static int line_starts_kw(const char *line, size_t len, const char *kw) {
    size_t klen = strlen(kw);
    while (len > 0 && (*line == ' ' || *line == '\t')) {
        line++;
        len--;
    }
    if (len < klen || memcmp(line, kw, klen) != 0)
        return 0;
    return len == klen ||
           (!isalnum((unsigned char)line[klen]) && line[klen] != '_');
}

/* Extracts types, macros, and extern declarations for split --dev builds
 * from tagged runtime C source (SL_DEV_DECL_BEGIN..END blocks and
 * column-0 SL_API* definitions, SL_NO_TSAN first or not), skipping `#ifdef SLANG_NET_DNS` decls
 * unless the runtime chunk defines `SLANG_NET_DNS 1`. */
static void extract_dev_decls(StrBuf *dst, const char *src, size_t len,
                              int has_dns) {
    int in_decl_block = 0;
    int dns_depth = 0;
    size_t pos = 0;
    while (pos < len) {
        const char *ls = src + pos;
        const char *nl = (const char *)memchr(ls, '\n', len - pos);
        size_t next_pos = nl ? (size_t)(nl - src) + 1 : len;
        size_t line_len = nl ? (size_t)(nl - ls) : (len - pos);
        if (line_len > 0 && ls[line_len - 1] == '\r')
            line_len--;

        if (!in_decl_block) {
            if (dns_depth == 0) {
                if (line_starts_kw(ls, line_len, "#ifdef SLANG_NET_DNS")) {
                    dns_depth = 1;
                    pos = next_pos;
                    continue;
                }
            } else {
                if (line_starts_kw(ls, line_len, "#if") ||
                    line_starts_kw(ls, line_len, "#ifdef") ||
                    line_starts_kw(ls, line_len, "#ifndef")) {
                    dns_depth++;
                    pos = next_pos;
                    continue;
                }
                if (line_starts_kw(ls, line_len, "#endif")) {
                    dns_depth--;
                    pos = next_pos;
                    continue;
                }
            }
        }

        if (!in_decl_block && line_has_marker(ls, line_len, "/* SL_DEV_DECL_BEGIN */")) {
            in_decl_block = 1;
            pos = next_pos;
            continue;
        }
        if (in_decl_block) {
            if (line_has_marker(ls, line_len, "/* SL_DEV_DECL_END */")) {
                in_decl_block = 0;
                pos = next_pos;
                continue;
            }
            if (!(dns_depth > 0 && !has_dns))
                sb_append_n(dst, src + pos, next_pos - pos);
            pos = next_pos;
            continue;
        }

        if (dns_depth > 0 && !has_dns) {
            pos = next_pos;
            continue;
        }

        /* An SL_NO_TSAN before it is about the definition, not the
           declaration; stopping at it left sl_rc_flush_tcache undeclared,
           and no --dev --mem-verify build compiled. */
        size_t pfx = 0;
        if (line_len >= 11 && memcmp(ls, "SL_NO_TSAN ", 11) == 0)
            pfx = 11;
        const char *kw = ls + pfx;
        size_t kw_len = line_len - pfx;
        if (kw_len >= 7 && memcmp(kw, "SL_API ", 7) == 0)
            pfx += 7;
        else if (kw_len >= 14 && memcmp(kw, "SL_API_INLINE ", 14) == 0)
            pfx += 14;
        else if (kw_len >= 21 && memcmp(kw, "SL_API_ALWAYS_INLINE ", 21) == 0)
            pfx += 21;
        else {
            pos = next_pos;
            continue;
        }

        size_t q = pos + pfx;
        while (q < len && (src[q] == ' ' || src[q] == '\t'))
            q++;
        size_t start = q;
        int paren = 0, in_str = 0, in_chr = 0, in_blk = 0, in_ln = 0;
        char term = 0;
        while (q < len) {
            char c = src[q];
            if (in_ln) {
                if (c == '\n')
                    in_ln = 0;
                q++;
                continue;
            }
            if (in_blk) {
                if (c == '*' && q + 1 < len && src[q + 1] == '/') {
                    in_blk = 0;
                    q += 2;
                } else {
                    q++;
                }
                continue;
            }
            if (in_str) {
                if (c == '\\' && q + 1 < len)
                    q += 2;
                else {
                    if (c == '"')
                        in_str = 0;
                    q++;
                }
                continue;
            }
            if (in_chr) {
                if (c == '\\' && q + 1 < len)
                    q += 2;
                else {
                    if (c == '\'')
                        in_chr = 0;
                    q++;
                }
                continue;
            }
            if (c == '/' && q + 1 < len && src[q + 1] == '/') {
                in_ln = 1;
                q += 2;
                continue;
            }
            if (c == '/' && q + 1 < len && src[q + 1] == '*') {
                in_blk = 1;
                q += 2;
                continue;
            }
            if (c == '"') {
                in_str = 1;
                q++;
                continue;
            }
            if (c == '\'') {
                in_chr = 1;
                q++;
                continue;
            }
            if (c == '(')
                paren++;
            else if (c == ')' && paren > 0)
                paren--;
            else if (paren == 0 && (c == '=' || c == '{' || c == ';')) {
                term = c;
                break;
            }
            q++;
        }
        if (term) {
            size_t end_decl = q;
            while (end_decl > start &&
                   (src[end_decl - 1] == ' ' || src[end_decl - 1] == '\t' ||
                    src[end_decl - 1] == '\r' || src[end_decl - 1] == '\n'))
                end_decl--;
            if (end_decl > start) {
                sb_append(dst, "extern ");
                sb_append_n(dst, src + start, end_decl - start);
                sb_append(dst, ";\n");
            }
            if (term == '=') {
                q++;
                int s = 0, ch = 0, b = 0, l = 0;
                while (q < len) {
                    char c = src[q];
                    if (l) { if (c == '\n') l = 0; q++; continue; }
                    if (b) { if (c == '*' && q + 1 < len && src[q + 1] == '/') { b = 0; q += 2; } else q++; continue; }
                    if (s) { if (c == '\\' && q + 1 < len) q += 2; else { if (c == '"') s = 0; q++; } continue; }
                    if (ch) { if (c == '\\' && q + 1 < len) q += 2; else { if (c == '\'') ch = 0; q++; } continue; }
                    if (c == '/' && q + 1 < len && src[q + 1] == '/') { l = 1; q += 2; continue; }
                    if (c == '/' && q + 1 < len && src[q + 1] == '*') { b = 1; q += 2; continue; }
                    if (c == '"') { s = 1; q++; continue; }
                    if (c == '\'') { ch = 1; q++; continue; }
                    if (c == ';') { q++; break; }
                    q++;
                }
            }
            const char *after = (const char *)memchr(src + q, '\n', len - q);
            pos = after ? (size_t)(after - src) + 1 : len;
        } else {
            pos = next_pos;
        }
    }
}

static void emit_prog_split_headers(CG *cg) {
    emit_line(cg, "#define _GNU_SOURCE");
    emit_line(cg, "#define _XOPEN_SOURCE 700");
    emit_line(cg, "#define _DARWIN_C_SOURCE");
    emit_line(cg, "#include <stdio.h>");
    emit_line(cg, "#include <stdarg.h>");
    emit_line(cg, "#include <stdlib.h>");
    emit_line(cg, "#include <string.h>");
    emit_line(cg, "#include <errno.h>");
    emit_line(cg, "#include <sys/mman.h>");
    emit_line(cg, "#include <stdbool.h>");
    emit_line(cg, "#include <stdint.h>");
    emit_line(cg, "#include <stdatomic.h>");
    emit_line(cg, "#include <pthread.h>");
    emit_line(cg, "#include <signal.h>");
    emit_line(cg, "#include <stddef.h>");
    emit_line(cg, "#include <ucontext.h>");
    emit_line(cg, "#include <unistd.h>");
    emit_line(cg, "#include <sys/socket.h>");
    emit_line(cg, "#include <time.h>");
    emit_line(cg, "#include <limits.h>");
    emit_line(cg, "#include <math.h>");
    emit_line(cg, "#ifndef SL_NO_TSAN");
    emit_line(cg, "#define SL_NO_TSAN");
    emit_line(cg, "#endif");
    emit_line(cg, "#define SL_API_DECL extern");
    emit_mem_mode_defines(cg);
    emit_line(cg, "");
}

static size_t codegen_prepare(CG *cg, Package *pkgs, int npkgs, int main_index) {
    memset(cg, 0, sizeof(CG));
    cg->cur_pkg = pkgs[main_index].name;
    cg->main_pkg = pkgs[main_index].name;
    cg->main_body = pkgs[main_index].prog && !codegen_lib()
                        ? pkgs[main_index].prog->main_body
                                          : NULL;

    /* record which packages are compiler-provided natives */
    for (int i = 0; i < npkgs; i++) {
        if (!pkgs[i].native)
            continue;
        cg->nat_pkgs = (char **)xrealloc(
            cg->nat_pkgs, (size_t)(cg->nnat + 1) * sizeof(char *));
        cg->nat_pkgs[cg->nnat++] = pkgs[i].name;
    }

    collect_decls(cg, pkgs, npkgs);

    /* Rewrite every `Type.Variant`/`Type.from_int`/`Type.from_str`
     * reference into plain literal/sentinel-call nodes (see enum.c)
     * before anything else walks the tree, so infer/borrow/
     * move/mir/escape/codegen never need to know enums exist as a
     * dotted-name concept -- they only ever see the rewritten shapes.
     * Must run once, after collect_decls has populated cg->enums and
     * before the dry run below (which is just gen_whole_program
     * generating into a scratch buffer -- both it and the real run
     * must see the same, already-rewritten tree). */
    resolve_enum_refs(cg, pkgs, npkgs);

    /* Dry run: generation populates the opt/result monomorphization
     * tables as it goes, but typedefs must be emitted before any use.
     * Generate once into a scratch buffer to discover every
     * instantiation, then generate for real with complete tables. */
    StrBuf scratch;
    sb_init(&scratch);
    sb_reserve(&scratch, 65536);
    cg->out = &scratch;
    cg->collect_errors = 1;
    cg->dry_skip_emit = 1;
    cg->dry_est_bytes = 0;
    gen_whole_program(cg, pkgs, npkgs, main_index);
    cg->dry_skip_emit = 0;
    cg->collect_errors = 0;
    size_t est = cg->dry_est_bytes + scratch.len + 65536;
    free(scratch.data);
    if (diag_count())
        exit(1); /* every error found was reported by cg_error */
    check_callbacks(cg);
    check_exports(cg);
    cg->dry_done = 1;

    /* The analysis passes run here, after the dry run and before the
     * glob-bookkeeping reset just below: package-level (non-main)
     * globals only exist in cg->globs once emit_globals (called from
     * gen_whole_program) has registered them via glob_push, and a
     * function body referencing one of its own package's globals
     * (e.g. httpkit's find_blank_line reading the package-level `CR`)
     * needs that to already be resolvable. Running them any earlier
     * rejects such a program with a spurious "undefined variable"
     * (demo/main.sl, httpkit.sl's CR/LF/SPACE). */
    compute_escape(cg, pkgs, npkgs, main_index);
    compute_moves(cg, pkgs, npkgs, main_index);
    compute_mir(cg, pkgs, npkgs, main_index);
    compute_borrowck(cg, pkgs, npkgs, main_index);

    /* Every instance the program needs was discovered by the dry run, and
     * the passes just above have now walked them all. One appearing later
     * would be generated but never checked, so say so instead. */
    cg->insts_frozen = 1;

    /* emit_globals (called from gen_whole_program) registers package
     * globals as it emits them; undo that bookkeeping before the real
     * run re-emits and re-registers the same globals, or it trips its
     * own duplicate-declaration check. opts/res are deliberately left
     * to accumulate across both passes (that's the point of the dry
     * run); globs has no such purpose here. */
    cg->globs.count = 0;
    cg_cache_clear_one(&cg->glob_map);
    return est;
}

static void codegen_finish(CG *cg, StrBuf *prog_out, int *out_want_tls,
                           int *out_want_dns, int *out_want_crypto,
                           int *out_want_sql, int *out_want_compress,
                           int *out_want_fswatch) {
    if (cg->n_elem_val != cg->elem_val_emitted) {
        fprintf(stderr, "slang: internal error: %d container element types "
                        "registered after the element table was emitted\n",
                cg->n_elem_val - cg->elem_val_emitted);
        exit(1);
    }
    if (cg->n_uw_drop != cg->uw_drop_emitted) {
        fprintf(stderr, "slang: internal error: %d panic drop types "
                        "registered after the drop table was emitted\n",
                cg->n_uw_drop - cg->uw_drop_emitted);
        exit(1);
    }
    *out_want_tls = cg->want_tls;
    *out_want_dns = cg->want_dns;
    *out_want_crypto = want_pkg(cg, "crypto");
    *out_want_sql = want_pkg(cg, "sql");
    *out_want_compress = want_pkg(cg, "compress") | cg->want_compress_ext;
    if (out_want_fswatch)
        *out_want_fswatch = cg->want_fswatch;

    /* Generics hardening: every instance is its own copy in the binary, so
     * a program that instantiates a big template at many types bloats
     * silently. Warn when the copies are a real share of the program --
     * over SLANG_INSTANCE_WARN percent (default 25) of its own C, the
     * runtime excluded, and over 512 KB of it -- and name the templates
     * that cost the most. It used to warn on a count, more than 64
     * instances, which every zokor service passes with no bloat at all:
     * say has 931, almost all a 10-line rows_as or query_all per row type,
     * 7% of its C. A warning, not an error, since big is sometimes exactly
     * what was asked for. */
    {
        size_t prog = prog_out->len > cg->prog_c_start
                          ? prog_out->len - cg->prog_c_start
                          : 0;
        long pct = 25;
        const char *env = getenv("SLANG_INSTANCE_WARN");
        if (env && env[0]) {
            char *end = NULL;
            long v = strtol(env, &end, 10);
            if (end != env && v >= 0 && v <= 100)
                pct = v;
        }
        /* a test sets the percentage to 0 to see the report on a small
           program; the size floor applies only to the default */
        size_t floor = env && env[0] ? 0 : (size_t)512 * 1024;
        if (prog > 0 && cg->inst_c_bytes > floor &&
            cg->inst_c_bytes * 100 > (size_t)pct * prog) {
            qsort(cg->inst_costs, (size_t)cg->ninst_costs,
                  sizeof(*cg->inst_costs), inst_cost_cmp);
            int ninst = 0;
            for (int i = 0; i < cg->ninst_costs; i++)
                ninst += cg->inst_costs[i].count;
            fprintf(stderr,
                    "slang: warning: generic instances are %d%% of this "
                    "program's C (%d copies, %s of %s); the largest:\n",
                    (int)(cg->inst_c_bytes * 100 / prog), ninst,
                    inst_size(cg->inst_c_bytes), inst_size(prog));
            for (int i = 0; i < cg->ninst_costs && i < 5; i++)
                fprintf(stderr, "  %s: %d %s, %s\n", cg->inst_costs[i].tmpl,
                        cg->inst_costs[i].count,
                        cg->inst_costs[i].count == 1 ? "copy" : "copies",
                        inst_size(cg->inst_costs[i].bytes));
        }
    }
}

void codegen_program(Package *pkgs, int npkgs, int main_index,
                     StrBuf *out, int *out_want_tls, int *out_want_dns,
                     int *out_want_crypto,
                     int *out_want_sql, int *out_want_compress,
                     int *out_want_fswatch) {
    CG cg;
    size_t est = codegen_prepare(&cg, pkgs, npkgs, main_index);
    sb_reserve(out, est);
    out->len = 0;
    out->data[0] = '\0';
    cg.out = out;
    gen_whole_program(&cg, pkgs, npkgs, main_index);
    if (codegen_lib())
        lib_header(&cg);
    codegen_finish(&cg, out, out_want_tls, out_want_dns, out_want_crypto,
                   out_want_sql, out_want_compress, out_want_fswatch);
}

void dev_unit_flush(CG *cg) {
    if (cg->split_emit_mode != 3 || !cg->dev_units)
        return;
    DevUnits *du = cg->dev_units;
    if (du->nunits == du->units_cap) {
        du->units_cap = du->units_cap ? du->units_cap * 2 : 16;
        du->units = (StrBuf *)xrealloc(
            du->units, sizeof(StrBuf) * (size_t)du->units_cap);
    }
    StrBuf *u = &du->units[du->nunits++];
    sb_init(u);
    sb_reserve(u, 192u * 1024u);
    cg->out = u;
}

void dev_unit_maybe_flush(CG *cg, size_t min_bytes) {
    if (cg->split_emit_mode == 3 && cg->dev_units && cg->out &&
        cg->out->len >= min_bytes)
        dev_unit_flush(cg);
}

void dev_units_free(DevUnits *du) {
    if (!du)
        return;
    free(du->common_h.data);
    du->common_h.data = NULL;
    du->common_h.len = du->common_h.cap = 0;
    for (int i = 0; i < du->nunits; i++)
        free(du->units[i].data);
    free(du->units);
    du->units = NULL;
    du->nunits = 0;
    du->units_cap = 0;
}

void codegen_program_dev_units(Package *pkgs, int npkgs, int main_index,
                               StrBuf *rt_out, DevUnits *units_out,
                               int *out_want_tls, int *out_want_dns,
                               int *out_want_crypto,
                               int *out_want_sql, int *out_want_compress,
                               int *out_want_fswatch) {
    CG cg;
    size_t est = codegen_prepare(&cg, pkgs, npkgs, main_index);

    force_native_result_types(&cg);

    sb_reserve(rt_out, 512u * 1024u);
    rt_out->len = 0;
    rt_out->data[0] = '\0';
    cg.split_emit_mode = 1;
    cg.out = rt_out;
    emit_line(&cg, "#define SL_API");
    emit_line(&cg, "#define SL_API_DECL extern");
    emit_line(&cg, "#define SL_API_INLINE");
    emit_line(&cg, "#define SL_API_ALWAYS_INLINE");
    emit_line(&cg, "");
    emit_prelude(&cg);
    size_t rt_core_end = rt_out->len;
    emit_opt_res_forward_decls_filtered(&cg, 1);
    emit_native_opt_res_defs(&cg);
    size_t rt_pkgs_start = rt_out->len;
    emit_native_runtime(&cg);
    emit_json_runtime(&cg);
    emit_pg_rows_runtime(&cg);
    emit_inspect_runtime(&cg);

    int has_dns = (rt_out->len > rt_pkgs_start &&
                   strstr(rt_out->data + rt_pkgs_start,
                          "#define SLANG_NET_DNS 1") != NULL);

    size_t prog_est = est > rt_out->len ? est - rt_out->len : 0;
    size_t unit_target = DEV_UNIT_TARGET;
    if (prog_est > DEV_UNIT_TARGET * 16u)
        unit_target = prog_est / 16u;
    cg.dev_unit_target = unit_target;
    cg.dev_unit_pkg_min = unit_target / 3u;
    if (cg.dev_unit_pkg_min < DEV_UNIT_PKG_MIN)
        cg.dev_unit_pkg_min = DEV_UNIT_PKG_MIN;

    memset(units_out, 0, sizeof(*units_out));
    sb_init(&units_out->common_h);
    sb_reserve(&units_out->common_h, est < 256u * 1024u ? est : 256u * 1024u);
    cg.split_emit_mode = 3;
    cg.hdr = &units_out->common_h;
    cg.dev_units = units_out;
    cg.out = &units_out->common_h;

    emit_prog_split_headers(&cg);
    /* Unconditional, like emit_prelude: the runtime unit is always built
       tritier, and sl_task's layout needs sl_t2_arena from here. */
    emit_runtime_file(&cg, "sl_mem.h");
    extract_dev_decls(&units_out->common_h, rt_out->data, rt_core_end, has_dns);
    emit_opt_res_forward_decls_filtered(&cg, 1);
    emit_native_opt_res_defs(&cg);
    if (rt_out->len > rt_pkgs_start)
        extract_dev_decls(&units_out->common_h, rt_out->data + rt_pkgs_start,
                          rt_out->len - rt_pkgs_start, has_dns);
    emit_opt_res_forward_decls_filtered(&cg, 0);
    emit_struct_fwd_decls(&cg);
    emit_enum_fwd_decls(&cg);
    emit_fn_types(&cg);
    emit_struct_and_value_res_types(&cg);
    emit_opt_res_types(&cg);

    dev_unit_flush(&cg);
    emit_tritier_type_table(&cg);
    emit_enum_tables(&cg);
    emit_json_codecs(&cg);
    emit_pg_rows_codecs(&cg);
    emit_inspect_codecs(&cg);
    emit_program_body_and_main(&cg, pkgs, npkgs, main_index);

    StrBuf prog_total = {0};
    prog_total.len = dev_units_total_bytes(units_out);
    codegen_finish(&cg, &prog_total, out_want_tls, out_want_dns,
                   out_want_crypto, out_want_sql, out_want_compress,
                   out_want_fswatch);
}

/* ---- leaf functions ------------------------------------------------
 *
 * A function that provably reaches no checkpoint -- no allocation, no
 * park, no loop (its back edge polls), and no call but to builtins and
 * leaf natives -- is a leaf. That is most small helpers on a hot path:
 * http's put_str is one wire_put and one addition. A loop calling only
 * leaves can skip its poll (expr_is_leaf, stmt.c).
 *
 * Decided on the source, conservatively: a small typing of the body
 * (parameters and lets) tells a numeric `+` from a str one, which
 * allocates. Anything not listed -- a loop, a guard, an index, a method,
 * a str concat, a call to another slang function (no recursion, so no
 * stack growth a checkpoint would have checked) -- makes the function not
 * a leaf. A leaf's own frame is small, inside the margin every checkpoint
 * leaves, like a leaf native's.
 *
 * Values that are plain C values are leaf-safe to build: `none`,
 * `some(x)` (an opt is { has, v }, held by value), and a literal of a
 * value struct (not a gc struct) whose fields are all scalars. That is
 * what a small arithmetic helper returns -- decimal's five-limb add is
 * one such literal wrapped in some(). */

typedef struct {
    const char *names[64];
    const char *types[64];
    int n;
    Block *globals; /* the package's top level, for its scalar constants */
} LeafEnv;

static const char *leaf_env_get(LeafEnv *env, const char *name) {
    for (int i = env->n - 1; i >= 0; i--)
        if (!strcmp(env->names[i], name))
            return env->types[i];
    return NULL;
}

static int leaf_env_put(LeafEnv *env, const char *name, const char *type) {
    if (env->n >= 64)
        return 0;
    env->names[env->n] = name;
    env->types[env->n] = type;
    env->n++;
    return 1;
}

static int leaf_scalar(const char *t) {
    return t && (is_int(t) || is_flt(t) || !strcmp(t, "bool"));
}

/* 1 for an int literal, 2 for a float literal, either possibly negated;
 * else 0. An untyped literal takes the type of the operand beside it. */
static int leaf_num_literal(Expr *e) {
    if (e && e->kind == EX_UNARY && !strcmp(e->as.unary.op, "-"))
        e = e->as.unary.operand;
    if (!e)
        return 0;
    if (e->kind == EX_INT && !e->as.int_lit.enum_ty)
        return 1;
    if (e->kind == EX_FLOAT)
        return 2;
    return 0;
}

static const char *leaf_glob_type(LeafEnv *env, const char *name);

/* leaf_num_literal, or the same for a package-level constant of literal
 * form: `(x as u64) + SEED` adds a u64 the way `(x as u64) + 1` does. */
static int leaf_lit_kind(LeafEnv *env, Expr *e) {
    int k = leaf_num_literal(e);
    if (k || !e || e->kind != EX_IDENT || strchr(e->as.ident.name, '.') ||
        leaf_env_get(env, e->as.ident.name))
        return k;
    const char *gt = leaf_glob_type(env, e->as.ident.name);
    if (!gt)
        return 0;
    return !strcmp(gt, "int") ? 1 : !strcmp(gt, "float") ? 2 : 0;
}

/* The type of a package-level scalar constant (`let N = 64;`), as
 * emit_globals will declare it, or NULL. Reading one is a load from a C
 * static: nothing to allocate. Only the literal forms literal_type
 * accepts without error are recognised; anything else is not a leaf. */
static const char *leaf_glob_type(LeafEnv *env, const char *name) {
    if (!env->globals)
        return NULL;
    for (int i = 0; i < env->globals->count; i++) {
        Stmt *s = env->globals->stmts[i];
        if (s->kind != ST_LET || strcmp(s->as.let.name, name))
            continue;
        const char *ann = s->as.let.type_ann;
        if (ann)
            return is_int(ann) || is_flt(ann) || !strcmp(ann, "bool") ? ann
                                                                     : NULL;
        Expr *init = s->as.let.init;
        if (init->kind == EX_UNARY)
            init = init->as.unary.operand;
        switch (leaf_num_literal(init)) {
        case 1:
            return init->as.int_lit.big_u64 ? "u64" : "int";
        case 2:
            return "float";
        default:
            return s->as.let.init->kind == EX_BOOL ? "bool" : NULL;
        }
    }
    return NULL;
}

/* The value struct a type names, or NULL: as written ("pkg.Pt", or a
 * borrow of one), or a bare name in the package being analysed ("Pt",
 * the way a signature holds it). Never an error: this is an analysis,
 * and a type it cannot place only makes a function not a leaf. */
static StructDef *leaf_struct(CG *cg, const char *t) {
    if (!t)
        return NULL;
    if (!strncmp(t, "&mut ", 5))
        t += 5;
    else if (t[0] == '&')
        t += 1;
    StructDef *sd = struct_find_canon(cg, t);
    if (!sd && !strchr(t, '.') && !strchr(t, '[') && cg->cur_pkg) {
        char *q = xasprintf("%s.%s", cg->cur_pkg, t);
        sd = struct_find_canon(cg, q);
        free(q);
    }
    if (!sd || sd->is_gc)
        return NULL;
    return sd;
}

/* Like leaf_struct, but a gc struct too. Reading a field of a gc object
 * is a load through a pointer the caller already holds, and storing a
 * scalar into one touches no reference count. Pointer-typed fields are
 * still never stored (leaf_stmt). */
static StructDef *leaf_struct_any(CG *cg, const char *t) {
    StructDef *sd = leaf_struct(cg, t);
    if (sd || !t)
        return sd;
    if (!strncmp(t, "&mut ", 5))
        t += 5;
    else if (t[0] == '&')
        t += 1;
    sd = struct_find_canon(cg, t);
    if (!sd && !strchr(t, '.') && !strchr(t, '[') && cg->cur_pkg) {
        char *q = xasprintf("%s.%s", cg->cur_pkg, t);
        sd = struct_find_canon(cg, q);
        free(q);
    }
    return sd;
}

/* The type of a folded field path ("p.x", "w.inner.n") rooted at a local
 * of struct type (value or gc), or at a `&`/`&mut` borrow of one; NULL
 * for anything else (a package name, an unknown field). Reading such a
 * field, or storing a scalar into one, touches no reference count,
 * whatever memory it lands in. */
static const char *leaf_path_type(CG *cg, LeafEnv *env, const char *full) {
    const char *dot = strchr(full, '.');
    if (!dot)
        return NULL;
    char base[128];
    size_t bl = (size_t)(dot - full);
    if (bl >= sizeof base)
        return NULL;
    memcpy(base, full, bl);
    base[bl] = 0;
    const char *cur = leaf_env_get(env, base);
    if (!cur)
        return NULL;
    const char *rest = dot + 1;
    while (cur && *rest) {
        StructDef *sd = leaf_struct_any(cg, cur);
        if (!sd)
            return NULL;
        const char *nd = strchr(rest, '.');
        size_t fl = nd ? (size_t)(nd - rest) : strlen(rest);
        const char *ft = NULL;
        for (int i = 0; i < sd->nfields; i++)
            if (strlen(sd->fields[i]) == fl && !strncmp(sd->fields[i], rest, fl))
                ft = sd->ftypes[i];
        cur = ft;
        rest = nd ? nd + 1 : rest + fl;
    }
    return cur;
}

/* The type of `e` when it is leaf-safe, else NULL. */
static const char *leaf_expr(CG *cg, LeafEnv *env, Expr *e) {
    if (!e)
        return NULL;
    switch (e->kind) {
    case EX_INT:
        return e->as.int_lit.enum_ty ? NULL : "int";
    case EX_FLOAT:
        return "float";
    case EX_BOOL:
        return "bool";
    case EX_STRING:
        return "str";
    case EX_IDENT: {
        const char *t = leaf_env_get(env, e->as.ident.name);
        if (t)
            return t;
        /* `none` is a value; typed "opt" only to say "not void", like
           ok()/err() below */
        if (!strcmp(e->as.ident.name, "none"))
            return "opt";
        if (!strchr(e->as.ident.name, '.')) {
            const char *gt = leaf_glob_type(env, e->as.ident.name);
            if (gt)
                return gt;
        }
        /* A field path the parser folded into one dotted name ("p.x",
           "a.b.c"), from a local, a value struct or a borrow of one. */
        if (strchr(e->as.ident.name, '.')) {
            const char *ft = leaf_path_type(cg, env, e->as.ident.name);
            if (ft)
                return ft;
        }
        char *left, *right; /* math.pi: a constant, folded by the C compiler */
        if (split_dotted(e->as.ident.name, &left, &right)) {
            const char *pkg = import_try(cg, left);
            if (pkg && !strcmp(pkg, "math") && is_native_pkg(cg, pkg)) {
                const MathConst *mc = math_const_find(right);
                if (mc)
                    return mc->slang;
            }
        }
        return NULL;
    }
    case EX_UNARY: {
        const char *t = leaf_expr(cg, env, e->as.unary.operand);
        return leaf_scalar(t) ? t : NULL;
    }
    case EX_BINARY: {
        const char *op = e->as.binary.op;
        const char *a = leaf_expr(cg, env, e->as.binary.lhs);
        const char *b = leaf_expr(cg, env, e->as.binary.rhs);
        if (!a || !b)
            return NULL;
        /* `x * 5` with x a u64: the literal is a u64 too. Either side,
           in arithmetic and comparisons alike. */
        if (strcmp(a, b)) {
            int la = leaf_lit_kind(env, e->as.binary.lhs);
            int lb = leaf_lit_kind(env, e->as.binary.rhs);
            if (lb == 1 && is_int(a))
                b = a;
            else if (la == 1 && is_int(b))
                a = b;
            else if (lb == 2 && is_flt(a))
                b = a;
            else if (la == 2 && is_flt(b))
                a = b;
        }
        if (!strcmp(op, "&&") || !strcmp(op, "||"))
            return (!strcmp(a, "bool") && !strcmp(b, "bool")) ? "bool" : NULL;
        if (!strcmp(op, "==") || !strcmp(op, "!=") || !strcmp(op, "<") ||
            !strcmp(op, ">") || !strcmp(op, "<=") || !strcmp(op, ">=")) {
            /* str comparison is strcmp: no allocation */
            if (!strcmp(a, b) && (leaf_scalar(a) || is_str(a)))
                return "bool";
            return NULL;
        }
        if (!strcmp(op, "??"))
            return NULL;
        /* a shift keeps its left operand's type, whatever int counts */
        if ((!strcmp(op, "<<") || !strcmp(op, ">>")) && is_int(a) && is_int(b))
            return a;
        /* arithmetic and bit operators: same scalar type only (a str `+`
           allocates; mixed widths are left to the general path) */
        if (!strcmp(a, b) && (is_int(a) || is_flt(a)))
            return a;
        return NULL;
    }
    case EX_STRUCTLIT: {
        /* A value struct of scalars is a C compound literal: nothing to
           allocate. A gc struct allocates; a str, list or nested struct
           field is left to the general path. */
        StructDef *sd = leaf_struct(cg, e->as.structlit.inst
                                            ? e->as.structlit.inst
                                            : e->as.structlit.tyname);
        if (!sd || e->as.structlit.nfields != sd->nfields)
            return NULL;
        for (int i = 0; i < e->as.structlit.nfields; i++) {
            const char *ft = NULL;
            for (int k = 0; k < sd->nfields; k++)
                if (!strcmp(sd->fields[k], e->as.structlit.fields[i]))
                    ft = sd->ftypes[k];
            if (!leaf_scalar(ft))
                return NULL;
            const char *vt = leaf_expr(cg, env, e->as.structlit.vals[i]);
            if (!vt || strcmp(vt, ft))
                return NULL;
        }
        return sd->canonical;
    }
    case EX_FIELD: {
        const char *bt = leaf_expr(cg, env, e->as.field.base);
        if (!bt)
            return NULL;
        StructDef *sd = leaf_struct_any(cg, bt);
        if (!sd)
            return NULL;
        for (int i = 0; i < sd->nfields; i++)
            if (!strcmp(sd->fields[i], e->as.field.name))
                return sd->ftypes[i];
        return NULL;
    }
    case EX_INDEX: {
        /* A list of scalars or bytes, by an int: bounds-checked, and the
           failed check never returns (sl_rt_error_at), so the path that
           continues allocates nothing -- the rule stmt.c's leaf loops use.
           A map index (its miss path), a str or a list of pointers is
           left to the general path. */
        const char *bt = leaf_expr(cg, env, e->as.index.base);
        const char *it = leaf_expr(cg, env, e->as.index.index);
        if (!bt || !it || !is_int(it))
            return NULL;
        if (is_bytes(bt))
            return "int";
        if (is_arr(bt)) {
            char *el = arr_elem(bt);
            if (leaf_scalar(el))
                return el;
            free(el);
        }
        return NULL;
    }
    case EX_CAST: {
        /* between scalars, `as` is a C cast */
        const char *t = leaf_expr(cg, env, e->as.cast.operand);
        const char *to = e->as.cast.ty;
        if (!leaf_scalar(t) || !leaf_scalar(to))
            return NULL;
        return to;
    }
    case EX_SWITCH: {
        /* A switch over a scalar or str with constant labels is an
           if-chain of comparisons (strcmp for a str): it allocates
           nothing unless an arm does. A table of constants written as
           one compiles to a static lookup table. */
        const char *st = leaf_expr(cg, env, e->as.switch_expr.scrut);
        if (!st || !(leaf_scalar(st) || is_str(st)))
            return NULL;
        const char *t0 = NULL;
        for (int i = 0; i < e->as.switch_expr.ncases; i++) {
            SwitchExprCase *c = &e->as.switch_expr.cases[i];
            for (int k = 0; k < c->nvals; k++)
                if (!leaf_expr(cg, env, c->vals[k]))
                    return NULL;
            const char *vt = leaf_expr(cg, env, c->value);
            if (!vt || (t0 && strcmp(t0, vt)))
                return NULL;
            t0 = vt;
        }
        if (e->as.switch_expr.def) {
            const char *vt = leaf_expr(cg, env, e->as.switch_expr.def);
            if (!vt || (t0 && strcmp(t0, vt)))
                return NULL;
            t0 = vt;
        }
        return leaf_scalar(t0) ? t0 : NULL;
    }
    case EX_CALL: {
        const char *name = e->as.call.name;
        const char *argt[8] = {0};
        for (int i = 0; i < e->as.call.nargs; i++) {
            const char *at = leaf_expr(cg, env, e->as.call.args[i]);
            if (!at)
                return NULL;
            if (i < 8)
                argt[i] = at;
        }
        if (!strcmp(name, "len") || !strcmp(name, "wire_put") ||
            !strcmp(name, "wire_put_bytes"))
            return "int";
        /* A result is a value: ok()/err() of a leaf argument allocate and
         * park nothing. Typed "result" only to say "not void"; it never
         * equals a declared type, so a binding of one is not a leaf. */
        if ((!strcmp(name, "ok") || !strcmp(name, "err")) &&
            e->as.call.nargs == 1 && !e->as.call.callee)
            return "result";
        if (!strcmp(name, "some") && e->as.call.nargs == 1 && !e->as.call.callee)
            return "opt";
        char *left, *right;
        if (split_dotted(name, &left, &right)) {
            const char *pkg = import_try(cg, left);
            if (pkg && is_native_pkg(cg, pkg) && native_is_leaf(pkg, right)) {
                /* math's return type depends on its arguments' (T) */
                const NatSig *ms = !strcmp(pkg, "math")
                                       ? native_find_sig(pkg, right) : NULL;
                if (ms) {
                    if (e->as.call.nargs != ms->nargs)
                        return NULL;
                    const char *t = math_type_of_args(
                        ms, e->as.call.args, argt, e->line);
                    return t ? math_ret_type(ms, t) : ms->ret;
                }
                const NatSig *sigs[256];
                int n = native_sigs_of(pkg, sigs, 256);
                for (int i = 0; i < n; i++)
                    if (!strcmp(sigs[i]->name, right))
                        return sigs[i]->ret;
            }
        }
        /* A function already found to be a leaf in an earlier round of
           compute_leaf_fns: calling it reaches no checkpoint either. A local
           of function type by that name is a function value, not it. */
        if (!e->as.call.callee && split_dotted(name, &left, &right) &&
            !import_try(cg, left)) {
            /* recv.m(..) on a local or parameter: its type's method */
            FuncSig *fs = method_of_call_type(cg, leaf_env_get(env, left), right);
            if (fs && fs->leaf)
                return fs->ret_slang ? fs->ret_slang : "void";
            return NULL;
        }
        if (!e->as.call.callee && !(strchr(name, '.') == NULL &&
                                    leaf_env_get(env, name))) {
            FuncSig *fs = user_fn_of_call(cg, e);
            if (fs && fs->leaf)
                return fs->ret_slang ? fs->ret_slang : "void";
        }
        return NULL;
    }
    default:
        return NULL;
    }
}

static int leaf_block(CG *cg, LeafEnv *env, Block *b);

static int leaf_stmt(CG *cg, LeafEnv *env, Stmt *s) {
    switch (s->kind) {
    case ST_LET: {
        const char *t = leaf_expr(cg, env, s->as.let.init);
        if (!t || s->as.let.stack)
            return 0;
        if (s->as.let.type_ann) {
            const char *ann = canon_type(cg, s->as.let.type_ann, s->line);
            /* `let w: u64 = 0;`: the literal takes the annotation */
            int lit = leaf_num_literal(s->as.let.init);
            if ((lit == 1 && is_int(ann)) || (lit == 2 && is_flt(ann)))
                t = ann;
            if (strcmp(ann, t))
                return 0;
        }
        return leaf_env_put(env, s->as.let.name, t);
    }
    case ST_ASSIGN: {
        Expr *tg = s->as.assign.target;
        if (tg->kind == EX_INDEX) {
            /* a scalar into a list of scalars or bytes */
            const char *et = leaf_expr(cg, env, tg);
            const char *vt = leaf_expr(cg, env, s->as.assign.value);
            if (!et || !vt || !leaf_scalar(et))
                return 0;
            int lit = leaf_lit_kind(env, s->as.assign.value);
            return !strcmp(et, vt) || (lit == 1 && is_int(et)) ||
                   (lit == 2 && is_flt(et));
        }
        if (tg->kind != EX_IDENT)
            return 0;
        if (strchr(tg->as.ident.name, '.')) {
            /* a scalar field of a local value struct or through a borrow */
            const char *ft = leaf_path_type(cg, env, tg->as.ident.name);
            const char *vt = leaf_expr(cg, env, s->as.assign.value);
            return leaf_scalar(ft) && vt && !strcmp(ft, vt);
        }
        const char *tt = leaf_env_get(env, tg->as.ident.name);
        const char *vt = leaf_expr(cg, env, s->as.assign.value);
        if (!tt || !vt)
            return 0;
        int lit = leaf_lit_kind(env, s->as.assign.value);
        return !strcmp(tt, vt) || (lit == 1 && is_int(tt)) ||
               (lit == 2 && is_flt(tt));
    }
    case ST_RETURN:
        return !s->as.ret.value || leaf_expr(cg, env, s->as.ret.value) != NULL;
    case ST_EXPR:
        return leaf_expr(cg, env, s->as.expr_stmt.expr) != NULL;
    case ST_IF: {
        if (s->as.if_stmt.from_guard)
            return 0;
        const char *ct = leaf_expr(cg, env, s->as.if_stmt.cond);
        if (!ct || strcmp(ct, "bool"))
            return 0;
        LeafEnv inner = *env;
        if (!leaf_block(cg, &inner, s->as.if_stmt.then_blk))
            return 0;
        if (s->as.if_stmt.else_blk) {
            LeafEnv inner2 = *env;
            if (!leaf_block(cg, &inner2, s->as.if_stmt.else_blk))
                return 0;
        }
        return 1;
    }
    default:
        return 0;
    }
}

static int leaf_block(CG *cg, LeafEnv *env, Block *b) {
    if (!b)
        return 1;
    for (int i = 0; i < b->count; i++)
        if (!leaf_stmt(cg, env, b->stmts[i]))
            return 0;
    return 1;
}

/* One round: the functions that are leaves given the leaves already
 * known, written to `found` (not yet marked, so no function in this
 * round counts on another found in the same round). */
/* Whether f, a plain function or a method of a non-generic struct, is a
 * leaf given the leaves already known. */
static int leaf_candidate(CG *cg, FuncDecl *f, Block *globals) {
    if (f->ntparams || f->is_extern || !f->body || !f->sig_idx)
        return 0;
    FuncSig *sig = cg->sigs.items[f->sig_idx - 1];
    if (sig->leaf)
        return 0;
    if (sig->method_of) {
        StructDef *msd = struct_find_canon(cg, sig->method_of);
        if (!msd || msd->inst)
            return 0;
    }
    LeafEnv env;
    env.n = 0;
    env.globals = globals;
    int ok = 1;
    for (int k = 0; k < sig->nparams && ok; k++)
        ok = leaf_env_put(&env, f->params[k], sig->param_slang[k]);
    return ok && leaf_block(cg, &env, f->body);
}

/* One round: the functions and methods that are leaves given the leaves
 * already known, written to `found` (not yet marked, so none in this
 * round counts on another found in the same round). */
static int leaf_round(CG *cg, Package *pkgs, int npkgs, FuncSig **found) {
    int nfound = 0;
    const char *saved = cg->cur_pkg;
    for (int i = 0; i < npkgs; i++) {
        if (pkgs[i].native)
            continue;
        cg->cur_pkg = pkgs[i].name;
        Program *prog = pkgs[i].prog;
        Block *top = prog->main_body;
        for (int j = 0; j < prog->nfuncs; j++)
            if (leaf_candidate(cg, prog->funcs[j], top))
                found[nfound++] = cg->sigs.items[prog->funcs[j]->sig_idx - 1];
        /* methods: impl blocks of non-generic structs (a generic one's
           impl is registered with its template and has no sig here) */
        for (int j = 0; j < top->count; j++) {
            Stmt *st = top->stmts[j];
            if (st->kind != ST_IMPL)
                continue;
            for (int q = 0; q < st->as.impl.nfuncs; q++) {
                FuncDecl *f = st->as.impl.funcs[q];
                if (leaf_candidate(cg, f, top))
                    found[nfound++] = cg->sigs.items[f->sig_idx - 1];
            }
        }
    }
    cg->cur_pkg = saved;
    return nfound;
}

/* A leaf may call a leaf found in an earlier round, so a chain of calls
 * between leaves is at most LEAF_ROUNDS deep. Each leaf frame is small
 * (no loop, scalars and pointers only), so the whole chain stays inside
 * the stack margin a checkpoint leaves, as one leaf did before.
 * Recursion never qualifies: a function is not a leaf while its own
 * round is being decided. */
#define LEAF_ROUNDS 4

void compute_leaf_fns(CG *cg, Package *pkgs, int npkgs) {
    FuncSig **found = (FuncSig **)xmalloc(sizeof(FuncSig *) *
                                          (size_t)(cg->sigs.count + 1));
    for (int round = 0; round < LEAF_ROUNDS; round++) {
        int n = leaf_round(cg, pkgs, npkgs, found);
        for (int i = 0; i < n; i++)
            found[i]->leaf = 1;
        if (!n)
            break;
    }
    free(found);
}
