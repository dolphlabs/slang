/* Split out of the original monolithic codegen.c -- see
 * internal.h for the shared CG state and cross-file API. */

#include "internal.h"
#include "liveness.h"
#include "../diag.h"

#include <setjmp.h>
#include <string.h>

/* ------------------------------------------------------------------ */
/* Lookup caches                                                       */
/* ------------------------------------------------------------------ */

/* The decl tables are plain arrays whose lookups are strcmp scans:
 * struct_find_canon, sig_find_in, method_find and the type predicates
 * below. On say's frontend about half of every sampled second sat in
 * those scans or in the strcmps underneath them -- each predicate call
 * re-walked the type tree field by field, each field asking for its
 * struct all over again. These caches (declared per CG in internal.h)
 * hold one hash row per distinct key; row values are real pointers, or
 * one of the two result encodings below. Rows answer only what their key
 * implies structurally: nothing here outlives a table append, the reset
 * hook see below. */

void cg_cache_clear_one(CGCache *c) {
    if (c->rows) {
        for (int j = 0; j < c->cap; j++)
            free(c->rows[j].key);
        free(c->rows);
    }
    c->rows = NULL;
    c->cap = c->count = 0;
}

void cg_lookup_reset(CG *cg) {
    /* Rows go away entirely: a cached negative answer ("no such struct",
     * "not copyable") is exactly what an append can invalidate, and the
     * append will be followed by asks whose answers depend on it. */
    CGCache *caches[] = {&cg->struct_map,     &cg->sig_map,  &cg->method_map,
                         &cg->drop_map,       &cg->copy_map, &cg->gc_ptr_map,
                         &cg->gc_roots_map,   &cg->import_map,
                         &cg->struct_pkg_map, &cg->glob_map};
    for (int i = 0; i < (int)(sizeof(caches) / sizeof(caches[0])); i++)
        cg_cache_clear_one(caches[i]);
    cg->sig_map_full = 0;
}

/* type_needs_drop / type_is_copy results, parked as 1 = no, 2 = yes
 * (cast through uintptr_t): a struct pointer can never be 1 or 2, so the
 * same row types serve every user of a cache unambiguously. */
#define SV_NO ((void *)(uintptr_t)1)
#define SV_YES ((void *)(uintptr_t)2)

/* FNV-1a: the same mix fnv64 uses to name instance C symbols, spelled
 * for a size_t over the key's bytes. Standard, and cheap to parallelize
 * with nothing: it is already called once per table look at most. */
static unsigned long long fnv_strkey(const char *s) {
    unsigned long long h = 1469598103934665603ULL;
    for (const unsigned char *p = (const unsigned char *)s; *p; p++)
        h = (h ^ *p) * 1099511628211ULL;
    return h;
}

static void sv_grow(CGCache *c) {
    CGCacheEnt *old = c->rows;
    int oldcap = c->cap, newcap = oldcap ? oldcap * 2 : 64;
    c->rows = (CGCacheEnt *)xmalloc(newcap * sizeof(CGCacheEnt));
    c->cap = newcap;
    for (int i = 0; i < newcap; i++)
        c->rows[i].key = NULL;
    for (int i = 0; i < oldcap; i++) {
        if (!old[i].key)
            continue;
        int slot = (int)(fnv_strkey(old[i].key) & (newcap - 1));
        while (c->rows[slot].key)
            slot = (slot + 1) & (newcap - 1);
        c->rows[slot] = old[i];
    }
    if (old)
        free(old);
}

static void sv_put(CGCache *c, const char *key, void *val) {
    if (c->count * 2 >= c->cap)
        sv_grow(c);
    int slot = (int)(fnv_strkey(key) & (c->cap - 1));
    while (c->rows[slot].key && strcmp(c->rows[slot].key, key))
        slot = (slot + 1) & (c->cap - 1);
    if (!c->rows[slot].key) {
        c->rows[slot].key = xstrdup(key);
        c->count++;
    }
    c->rows[slot].val = val;
}

/* NULL from here means "no cached row" -- or a cached miss, once the
 * caller installs SV_NO. A cached miss survives only until the next
 * cg_lookup_reset, which every caller trusts to have happened at every
 * append that could turn the miss into a hit. */
static void *sv_get(CGCache *c, const char *key) {
    if (c->cap == 0)
        return NULL;
    unsigned long long h = fnv_strkey(key);
    for (int slot = (int)(h & (c->cap - 1));; slot = (slot + 1) & (c->cap - 1)) {
        if (!c->rows[slot].key)
            return NULL;
        if (!strcmp(c->rows[slot].key, key))
            return c->rows[slot].val;
    }
}

void *cg_cache_get(CGCache *c, const char *key) {
    return sv_get(c, key);
}

void cg_cache_put(CGCache *c, const char *key, void *val) {
    sv_put(c, key, val);
}

/* Two-component cache key using stack buffer `buf` when possible. */
static char *sv_pair_key(char *buf, size_t cap, const char *a, const char *b) {
    size_t na = strlen(a), nb = strlen(b);
    if (na + nb + 2 <= cap) {
        memcpy(buf, a, na);
        buf[na] = '\x01';
        memcpy(buf + na + 1, b, nb);
        buf[na + nb + 1] = '\0';
        return buf;
    }
    return xasprintf("%s\x01%s", a, b);
}


/* ------------------------------------------------------------------ */
/* Diagnostics                                                         */
/* ------------------------------------------------------------------ */

/* Where cg_error resumes when one error should not end the compile: the
 * dry run arms it around each function (cg_recover_arm), so a program with
 * mistakes in three functions hears about all three in one compile. NULL
 * everywhere else, where an error ends the compile as it always has. */
static jmp_buf *cg_recover;

/* Past this many, the rest are more likely follow-on noise than news. */
#define CG_MAX_ERRORS 20

void cg_recover_arm(void *jb) { cg_recover = (jmp_buf *)jb; }

void cg_error(int line, const char *fmt, ...) {
    va_list ap;
    const char *inst;
    int req_line;
    char note[160] = "";
    generic_error_note(&inst, &req_line);
    if (inst)
        snprintf(note, sizeof(note), " (in %.72s%s, requested at line %d)",
                 inst, strlen(inst) > 72 ? "..." : "", req_line);
    va_start(ap, fmt);
    diag_vreport(diag_file, line, fmt, ap, note);
    va_end(ap);
    /* Not from inside a generic instance: building one has state of its
     * own (the instance tables, the type environment) that unwinding
     * mid-way could leave half-made. */
    if (cg_recover && !inst && diag_count() < CG_MAX_ERRORS) {
        jmp_buf *jb = cg_recover;
        cg_recover = NULL;
        longjmp(*jb, 1);
    }
    exit(1);
}

/* Levenshtein distance, or a large number when either name is too long to
 * be worth comparing. */
static int name_distance(const char *a, const char *b) {
    int la = (int)strlen(a), lb = (int)strlen(b);
    if (la > 63 || lb > 63)
        return 1000;
    int prev[64], cur[64];
    for (int j = 0; j <= lb; j++)
        prev[j] = j;
    for (int i = 1; i <= la; i++) {
        cur[0] = i;
        for (int j = 1; j <= lb; j++) {
            int sub = prev[j - 1] + (a[i - 1] != b[j - 1]);
            int del = prev[j] + 1, ins = cur[j - 1] + 1;
            cur[j] = sub < del ? (sub < ins ? sub : ins) : (del < ins ? del : ins);
        }
        memcpy(prev, cur, sizeof(int) * (size_t)(lb + 1));
    }
    return prev[lb];
}

/* The candidate that name is most plausibly a typo of: within one edit for
 * names under six characters, two from six on. NULL if none is that close
 * (a far guess is worse than no guess: it sends the reader the wrong way). */
const char *closest_name(const char *name, const char *const *cands, int n) {
    int limit = strlen(name) < 6 ? 1 : 2;
    const char *best = NULL;
    int best_d = limit + 1;
    for (int i = 0; i < n; i++) {
        if (!cands[i] || !strcmp(cands[i], name))
            continue;
        int d = name_distance(name, cands[i]);
        if (d < best_d) {
            best_d = d;
            best = cands[i];
        }
    }
    return best;
}

/* " (did you mean 'x'?)" for the closest of cands, or "". */
const char *did_you_mean(const char *name, const char *const *cands, int n) {
    const char *c = closest_name(name, cands, n);
    return c ? xasprintf(" (did you mean '%s'?)", c) : "";
}

/* Names a bare identifier could have meant here: locals in scope, the
 * package's globals and its functions. */
const char *suggest_value_name(CG *cg, const char *name) {
    int cap = cg->vars.count + cg->globs.count + cg->sigs.count + 1;
    const char **c = (const char **)xmalloc((size_t)cap * sizeof(char *));
    int n = 0;
    for (int i = 0; i < cg->vars.count; i++)
        c[n++] = cg->vars.items[i].name;
    for (int i = 0; i < cg->globs.count; i++)
        if (!strcmp(cg->globs.items[i].pkg, cg->cur_pkg))
            c[n++] = cg->globs.items[i].name;
    for (int i = 0; i < cg->sigs.count; i++)
        if (!cg->sigs.items[i]->method_of && !cg->sigs.items[i]->inst_key &&
            !strcmp(cg->sigs.items[i]->pkg, cg->cur_pkg))
            c[n++] = cg->sigs.items[i]->name;
    return did_you_mean(name, c, n);
}

/* A function in the main package names a variable that only exists as
 * a top-level `let` of the program. Those are locals of the program's
 * body, not globals, so a function cannot see them; agents in the
 * benchmark (bench/agent, ratelimit) hit "undefined variable 'LIMIT'"
 * four times and probed with scratch programs to find out why. */
const char *hint_top_level_let(CG *cg, const char *name) {
    if (!cg->in_function || !cg->main_body || !cg->main_pkg ||
        !cg->cur_pkg || strcmp(cg->cur_pkg, cg->main_pkg))
        return "";
    for (int i = 0; i < cg->main_body->count; i++) {
        Stmt *s = cg->main_body->stmts[i];
        if (s && s->kind == ST_LET && s->as.let.name &&
            !strcmp(s->as.let.name, name))
            return xasprintf(
                " (the top-level 'let %s' on line %d belongs to the "
                "program's own statements, which functions cannot see; "
                "pass it in as a parameter, keep it in a struct you pass, "
                "or return it from a function)",
                name, s->line);
    }
    return "";
}

static const char *const BUILTIN_NAMES[] = {
    "print", "println", "len", "push", "pop", "to_str", "inspect",
    "to_bytes", "to_int", "to_float", "to_le", "to_be", "from_le",
    "from_be", "has", "del", "exit", "panic", "assert", "some", "none",
    "ok", "err", "err_of", "nullptr", "bytes_ptr", "wire_put",
    "wire_put_bytes", "make_chan", "chan_send", "chan_recv", "chan_close",
    "make_mutex", "mutex_lock", "mutex_unlock", "mutex_trylock",
    "join_wait", "arena_new", "until_of", "until_never", "until_hit",
    "until_min",
    "fault_timeout", "fault_reset", "fault_closed", "fault_io",
    "fault_refused", "fault_kind", "fault_code", "fault_op", "peer_v4",
    "peer_port", "trip_new", "link_listen", "link_dial", "__enum_from_int",
    "__enum_from_str", "__enum_ctor", "__pg_rows_as",
};
#define N_BUILTINS ((int)(sizeof(BUILTIN_NAMES) / sizeof(BUILTIN_NAMES[0])))

/* Functions a call to pkg.name (pkg NULL: the current package, builtins
 * included) could have meant. */
const char *suggest_function(CG *cg, const char *pkg, const char *name) {
    const char *in = pkg ? pkg : cg->cur_pkg;
    int cap = cg->sigs.count + N_BUILTINS + 1;
    const char **c = (const char **)xmalloc((size_t)cap * sizeof(char *));
    int n = 0;
    for (int i = 0; i < cg->sigs.count; i++)
        if (!cg->sigs.items[i]->method_of && !cg->sigs.items[i]->inst_key &&
            !strcmp(cg->sigs.items[i]->pkg, in) &&
            (!pkg || cg->sigs.items[i]->is_pub))
            c[n++] = cg->sigs.items[i]->name;
    if (!pkg)
        for (int i = 0; i < N_BUILTINS; i++)
            if (BUILTIN_NAMES[i][0] != '_')
                c[n++] = BUILTIN_NAMES[i];
    return did_you_mean(name, c, n);
}

/* Methods of sd that `name` could have meant. */
const char *suggest_method(CG *cg, StructDef *sd, const char *name) {
    const char **c = (const char **)xmalloc(
        (size_t)(cg->sigs.count + 1) * sizeof(char *));
    int n = 0;
    for (int i = 0; i < cg->sigs.count; i++)
        if (cg->sigs.items[i]->method_of &&
            !strcmp(cg->sigs.items[i]->method_of, sd->canonical))
            c[n++] = cg->sigs.items[i]->name;
    return did_you_mean(name, c, n);
}

/* Fields of sd that `name` could have meant. */
const char *suggest_field(StructDef *sd, const char *name) {
    return did_you_mean(name, (const char *const *)sd->fields, sd->nfields);
}

/* ------------------------------------------------------------------ */
/* Small utilities                                                     */
/* ------------------------------------------------------------------ */


void sb_putc(StrBuf *sb, char c) { sb_append_n(sb, &c, 1); }

void sb_nl(StrBuf *sb) { sb_putc(sb, 10); }

/* Drop ONE redundant outer parenthesis pair, if the whole expression is
 * exactly one group.
 *
 * gen_expr parenthesizes every binary expression, so a condition reaches
 * `if (%s)` already wrapped and comes out as `if ((a == b))`. clang warns
 * on that by default (-Wparentheses-equality, since it is also how a
 * deliberate assignment-in-a-condition is written), and slangc passes no
 * -W flags, so every build of every program printed those warnings.
 *
 * Only strips when the leading '(' matches the FINAL character --
 * "(a) && (b)" must be left alone. String and char literals are skipped
 * so a paren inside one ("(" == c) cannot unbalance the count. Returns
 * a fresh string when it strips and the original pointer otherwise, so
 * the result is only ever read, never freed by the caller. */
const char *strip_outer_parens(const char *s) {
    if (!s || s[0] != '(')
        return s;
    if (s[1] == '{')
        return s; /* a GCC statement expression, ({ ...; v; }) -- the
                     parens are part of the construct, not redundant
                     grouping, and removing them leaves a bare block
                     that is not an expression at all. Safepoint
                     brackets are emitted in exactly this form, so
                     nearly every non-trivial condition hits this. */
    size_t n = strlen(s);
    if (n < 2 || s[n - 1] != ')')
        return s;
    int depth = 0;
    for (size_t i = 0; i < n; i++) {
        char c = s[i];
        if (c == '"' || c == '\'') {
            char q = c;
            for (i++; i < n; i++) {
                if (s[i] == '\\') { i++; continue; }
                if (s[i] == q) break;
            }
            continue;
        }
        if (c == '(') {
            depth++;
        } else if (c == ')') {
            depth--;
            if (depth != 0)
                continue;
            /* The pair closes at the very end, so it really does wrap
               everything. Anything else -- "(a) && (b)" -- is a pair
               that closes early and must be left exactly as it was. */
            if (i != n - 1)
                return s;
            char *out = (char *)xmalloc(n - 1);
            memcpy(out, s + 1, n - 2);
            out[n - 2] = 0;
            return out;
        }
    }
    return s;
}

/* Render a slang string as a C string literal (with quotes). */
/* Length of the valid UTF-8 sequence at p, or 0 if it is not one. */
static int utf8_seq_len(const unsigned char *p) {
    unsigned char c = p[0];
    int n = c >= 0xF0 && c <= 0xF4 ? 4 : c >= 0xE0 ? 3 : c >= 0xC2 && c < 0xE0 ? 2 : 0;
    if (n == 0 || c > 0xF4)
        return 0;
    for (int k = 1; k < n; k++)
        if ((p[k] & 0xC0) != 0x80)
            return 0;
    if (n == 3 && ((c == 0xE0 && p[1] < 0xA0) || (c == 0xED && p[1] >= 0xA0)))
        return 0;   /* overlong, or a surrogate */
    if (n == 4 && ((c == 0xF0 && p[1] < 0x90) || (c == 0xF4 && p[1] >= 0x90)))
        return 0;   /* overlong, or past U+10FFFF */
    return n;
}

/* Control bytes and bytes that are not valid UTF-8 (a str's \xHH escape
 * can make either) go out as three-digit octal escapes: a C hex escape
 * would swallow a hex digit that follows it ("\x1b" then "1m"), and clang
 * warns about invalid UTF-8 in a literal. Valid UTF-8 is copied as is. */
char *c_string_literal(const char *s) {
    StrBuf sb;
    sb_init(&sb);
    sb_putc(&sb, '"');
    const unsigned char *p = (const unsigned char *)s;
    while (*p) {
        unsigned char c = *p;
        switch (c) {
        case '"': sb_append_n(&sb, (const char[]){92, '"', 0}, 2); p++; continue;
        case 92:  sb_append_n(&sb, (const char[]){92, 92, 0}, 2); p++; continue;
        case 10:  sb_append_n(&sb, (const char[]){92, 'n', 0}, 2); p++; continue;
        case 9:   sb_append_n(&sb, (const char[]){92, 't', 0}, 2); p++; continue;
        case 13:  sb_append_n(&sb, (const char[]){92, 'r', 0}, 2); p++; continue;
        default:
            break;
        }
        if (c >= 32 && c < 127) {
            sb_putc(&sb, (char)c);
            p++;
            continue;
        }
        int n = c >= 0x80 ? utf8_seq_len(p) : 0;
        if (n > 0) {
            sb_append_n(&sb, (const char *)p, (size_t)n);
            p += n;
            continue;
        }
        sb_append_n(&sb,
                    (const char[]){92, (char)('0' + (c >> 6)),
                                   (char)('0' + ((c >> 3) & 7)),
                                   (char)('0' + (c & 7)), 0},
                    4);
        p++;
    }
    sb_putc(&sb, '"');
    return sb.data;
}

static const char *source_basename(const char *file) {
    const char *base = (file && file[0]) ? file : "<unknown>";
    const char *slash = strrchr(base, '/');
    if (slash && slash[1])
        base = slash + 1;
    const char *bslash = strrchr(base, '\\');
    if (bslash && bslash[1])
        base = bslash + 1;
    return base;
}

/* Quoted C string literal `"file.sl:line"` for symbol table metadata. */
char *src_loc_literal(const char *file, int line) {
    char *raw = xasprintf("%s:%d", source_basename(file), line);
    return c_string_literal(raw);
}

/* Quoted C string literal `"file.sl:line (fn)"` for spawn metadata. */
char *spawn_loc_literal(const char *file, int line, const char *fn_name) {
    const char *f = (file && file[0]) ? file : diag_file;
    char *raw = xasprintf("%s:%d (%s)", source_basename(f), line,
                          (fn_name && fn_name[0]) ? fn_name : "<fn>");
    return c_string_literal(raw);
}

/* Render raw bytes as a C string literal using 3-digit octal escapes
 * for anything non-printable, so embedded NULs survive verbatim. */
char *c_bytes_literal(const unsigned char *p, long long len) {
    StrBuf sb;
    sb_init(&sb);
    sb_putc(&sb, '"');
    for (long long i = 0; i < len; i++) {
        unsigned char c = p[i];
        if (c >= 32 && c < 127 && c != '"' && c != 92 && c != '?') {
            sb_putc(&sb, (char)c);
        } else {
            sb_append_n(&sb, (const char[]){92, '0' + (char)((c >> 6) & 7),
                                            '0' + (char)((c >> 3) & 7),
                                            '0' + (char)(c & 7), 0},
                        4);
        }
    }
    sb_putc(&sb, '"');
    return sb.data;
}

static int is_c_kw_or_macro(const char *s) {
    switch ((unsigned char)s[0]) {
    case '_':
        return !strcmp(s, "_Bool") || !strcmp(s, "_Alignas") ||
               !strcmp(s, "_Alignof") || !strcmp(s, "_Atomic") ||
               !strcmp(s, "_Complex") || !strcmp(s, "_Generic") ||
               !strcmp(s, "_Imaginary") || !strcmp(s, "_Noreturn") ||
               !strcmp(s, "_Static_assert") || !strcmp(s, "_Thread_local");
    case 'E': return !strcmp(s, "EOF");
    case 'N': return !strcmp(s, "NULL");
    case 'a': return !strcmp(s, "auto");
    case 'b': return !strcmp(s, "break");
    case 'c':
        return !strcmp(s, "case") || !strcmp(s, "char") ||
               !strcmp(s, "const") || !strcmp(s, "continue");
    case 'd':
        return !strcmp(s, "default") || !strcmp(s, "do") ||
               !strcmp(s, "double");
    case 'e':
        return !strcmp(s, "else") || !strcmp(s, "enum") ||
               !strcmp(s, "extern") || !strcmp(s, "errno");
    case 'f': return !strcmp(s, "float") || !strcmp(s, "for");
    case 'g': return !strcmp(s, "goto");
    case 'i':
        return !strcmp(s, "if") || !strcmp(s, "inline") ||
               !strcmp(s, "int") || !strcmp(s, "i386");
    case 'l': return !strcmp(s, "long") || !strcmp(s, "linux");
    case 'r':
        return !strcmp(s, "register") || !strcmp(s, "restrict") ||
               !strcmp(s, "return");
    case 's':
        return !strcmp(s, "short") || !strcmp(s, "signed") ||
               !strcmp(s, "sizeof") || !strcmp(s, "static") ||
               !strcmp(s, "struct") || !strcmp(s, "switch") ||
               !strcmp(s, "stdin") || !strcmp(s, "stdout") ||
               !strcmp(s, "stderr");
    case 't': return !strcmp(s, "typedef");
    case 'u':
        return !strcmp(s, "union") || !strcmp(s, "unsigned") ||
               !strcmp(s, "unix");
    case 'v': return !strcmp(s, "void") || !strcmp(s, "volatile");
    case 'w': return !strcmp(s, "while");
    default: return 0;
    }
}

/* Rename identifiers that collide with C keywords. */
char *sanitize_ident(const char *name) {
    if (is_c_kw_or_macro(name))
        return xasprintf("%s_", name);
    return xstrdup(name);
}

/* ------------------------------------------------------------------ */
/* Types (slang-level names mapped to C types at emission time)         */
/* ------------------------------------------------------------------ */

const char *map_type(const char *t) {
    if (!strcmp(t, "int"))    return "long long";
    if (!strcmp(t, "float"))  return "double";
    if (!strcmp(t, "str"))    return "const char *";
    if (!strcmp(t, "bool"))   return "bool";
    if (!strcmp(t, "bytes"))  return "sl_bytes *";
    if (!strcmp(t, "i8"))     return "int8_t";
    if (!strcmp(t, "i16"))    return "int16_t";
    if (!strcmp(t, "i32"))    return "int32_t";
    if (!strcmp(t, "i64"))    return "int64_t";
    if (!strcmp(t, "u8"))     return "uint8_t";
    if (!strcmp(t, "u16"))    return "uint16_t";
    if (!strcmp(t, "u32"))    return "uint32_t";
    if (!strcmp(t, "u64"))    return "uint64_t";
    if (!strcmp(t, "f32"))    return "float";
    if (!strcmp(t, "duration")) return "int64_t";
    if (!strcmp(t, "rawptr")) return "void *";
    if (!strcmp(t, "arena"))  return "sl_arena";
    if (!strcmp(t, "wire"))   return "sl_wire";
    if (!strcmp(t, "until"))  return "int64_t";
    if (!strcmp(t, "fault"))  return "sl_fault";
    if (!strcmp(t, "peer"))   return "sl_peer";
    if (!strcmp(t, "trip"))   return "sl_trip *";
    if (!strcmp(t, "link"))   return "sl_link";
    if (!strcmp(t, "mutex"))  return "sl_mutex *";
    if (t[0] == '[')          return "sl_arr *";
    return NULL;
}

int is_int(const char *t) {
    return !strcmp(t, "int") || !strcmp(t, "i8") || !strcmp(t, "i16") ||
           !strcmp(t, "i32") || !strcmp(t, "i64") || !strcmp(t, "u8") ||
           !strcmp(t, "u16") || !strcmp(t, "u32") || !strcmp(t, "u64") ||
           !strcmp(t, "duration");
}

int is_signed_int(const char *t) {
    return !strcmp(t, "int") || !strcmp(t, "i8") || !strcmp(t, "i16") ||
           !strcmp(t, "i32") || !strcmp(t, "i64") ||
           !strcmp(t, "duration");
}

int int_rank(const char *t) {
    if (!strcmp(t, "i8") || !strcmp(t, "u8")) return 0;
    if (!strcmp(t, "i16") || !strcmp(t, "u16")) return 1;
    if (!strcmp(t, "i32") || !strcmp(t, "u32")) return 2;
    return 3; /* i64, u64, int */
}

int is_flt(const char *t) {
    return !strcmp(t, "float") || !strcmp(t, "f32");
}

int is_num(const char *t) { return is_int(t) || is_flt(t); }

/* The fix for a value of one numeric type where another is wanted: they
 * never convert implicitly (a duration is not an int, an i32 not an i64),
 * but `as` converts any numeric type to any other. "" when the types are
 * not both numeric, so a caller can append it to any mismatch message. */
const char *num_cast_hint(const char *from, const char *to) {
    static char buf[128];
    if (!from || !to || !is_num(from) || !is_num(to) || !strcmp(from, to))
        return "";
    snprintf(buf, sizeof(buf), " (convert explicitly: `... as %s`)", to);
    return buf;
}
int is_str(const char *t) { return !strcmp(t, "str"); }
int is_bytes(const char *t) { return !strcmp(t, "bytes"); }
int is_rawptr(const char *t) { return !strcmp(t, "rawptr"); }
int is_wire(const char *t) { return !strcmp(t, "wire"); }
int is_until(const char *t) { return !strcmp(t, "until"); }
int is_fault(const char *t) { return !strcmp(t, "fault"); }
int is_peer(const char *t) { return !strcmp(t, "peer"); }
int is_trip(const char *t) { return !strcmp(t, "trip"); }
int is_link(const char *t) { return !strcmp(t, "link"); }
int is_mutex(const char *t) { return !strcmp(t, "mutex"); }
int is_fn(const char *t) { return t && !strncmp(t, "fn(", 3); }

/* Split "fn(A,B)->R" into its parts. Returns the parameter count;
 * *ret is the return type, or NULL for a void fn. Params are returned
 * as freshly allocated strings in *out (caller-owned, at most 32).
 *
 * Nesting is why this counts brackets rather than splitting on commas:
 * fn(map[str]int,fn(int)->bool)->str has commas at two different
 * depths, and only the outermost ones separate parameters. */
int fn_parts(const char *t, char ***out, char **ret) {
    const char *p, *start;
    int depth = 0, n = 0;
    char **ps = (char **)xmalloc(32 * sizeof(char *));
    *ret = NULL;
    *out = ps;
    if (!is_fn(t))
        return 0;
    p = t + 3;
    start = p;
    for (;; p++) {
        if (*p == '[' || *p == '(') {
            depth++;
            continue;
        }
        if (*p == ')' && depth == 0) {
            if (p > start) {
                if (n == 32)
                    return -1;
                ps[n] = (char *)xmalloc((size_t)(p - start) + 1);
                memcpy(ps[n], start, (size_t)(p - start));
                ps[n][p - start] = '\0';
                n++;
            }
            break;
        }
        if (*p == ']' || *p == ')') {
            depth--;
            continue;
        }
        if (*p == ',' && depth == 0) {
            if (n == 32)
                return -1;
            ps[n] = (char *)xmalloc((size_t)(p - start) + 1);
            memcpy(ps[n], start, (size_t)(p - start));
            ps[n][p - start] = '\0';
            n++;
            start = p + 1;
            continue;
        }
        if (!*p)
            return -1;
    }
    p++; /* past ')' */
    if (p[0] == '-' && p[1] == '>')
        *ret = xstrdup(p + 2);
    return n;
}

/* If `name` is a variable or package global holding a function value,
 * its fn type; otherwise NULL. Variables are checked before globals,
 * and both before any function of the same name, so a binding always
 * shadows rather than silently resolving to the function. */
const char *fn_var_type(CG *cg, const char *name) {
    VarSym *v = var_find(cg, name);
    if (v)
        return is_fn(v->slang) ? v->slang : NULL;
    if (!strchr(name, '.')) {
        GlobSym *g = glob_find(cg, cg->cur_pkg, name);
        if (g && is_fn(g->slang))
            return g->slang;
    }
    return NULL;
}

/* A throwaway FuncSig describing a value of fn type, so that a call
 * THROUGH a variable reuses every arity check, assignability check,
 * argument-sequencing step and safepoint the existing named-call path
 * already performs -- rather than growing a second, subtly different
 * copy of all of it. */
FuncSig *fn_sig_of_type(CG *cg, const char *t, const char *name, int line) {
    char **ps, *r;
    int np = fn_parts(t, &ps, &r);
    FuncSig *sig;
    (void)cg;
    if (np < 0)
        cg_error(line, "malformed function type '%s'", t);
    sig = (FuncSig *)xmalloc(sizeof(FuncSig));
    memset(sig, 0, sizeof(*sig));
    sig->name = xstrdup(name);
    sig->pkg = xstrdup("");
    sig->ret_slang = r;
    sig->param_slang = (const char **)ps;
    sig->nparams = np;
    sig->line = line;
    return sig;
}

/* C typedef name for a distinct fn type. Numbered rather than spelled
 * out of the slang type: a name built from "fn(map[str]int)->opt[str]"
 * needs so much escaping that the result is unreadable anyway, and a
 * comment on the typedef carries the real signature. */
const char *fn_cname(CG *cg, const char *t) {
    void *hit = sv_get(&cg->fn_type_map, t);
    if (hit)
        return cg->fns.items[(size_t)((uintptr_t)hit - 1)].cname;
    if (cg->fns.count == cg->fns.cap) {
        cg->fns.cap = cg->fns.cap ? cg->fns.cap * 2 : 8;
        cg->fns.items = (FnInst *)xrealloc(cg->fns.items,
                                           cg->fns.cap * sizeof(FnInst));
    }
    FnInst *f = &cg->fns.items[cg->fns.count++];
    f->slang = xstrdup(t);
    f->cname = xasprintf("sl_fn_%d", cg->fns.count - 1);
    sv_put(&cg->fn_type_map, t, (void *)(uintptr_t)cg->fns.count);
    return f->cname;
}

int type_is_arena(const char *t) {
    char *inner;
    TypeWrap w;
    if (!t)
        return 0;
    w = type_wrap(t, &inner);
    if (w != TW_NONE)
        return type_is_arena(inner);
    return !strcmp(t, "arena");
}

int type_is_link(const char *t) {
    char *inner;
    TypeWrap w;
    if (!t)
        return 0;
    w = type_wrap(t, &inner);
    if (w != TW_NONE)
        return type_is_link(inner);
    return !strcmp(t, "link");
}

int type_is_trip(const char *t) {
    char *inner;
    TypeWrap w;
    if (!t)
        return 0;
    w = type_wrap(t, &inner);
    if (w != TW_NONE)
        return type_is_trip(inner);
    return !strcmp(t, "trip");
}

int type_is_raw_ptr(const char *t) {
    char *inner;
    TypeWrap w = type_wrap(t, &inner);
    return w == TW_RAW || w == TW_RAWMUT || w == TW_PTR;
}
int is_arr(const char *t) { return t[0] == '['; }
int is_map(const char *t) { return !strncmp(t, "map[", 4); }

/* extern fn boundary: only types with an unambiguous, stable C
 * representation may cross into/out of foreign code. GC'd containers
 * (opt/result/map/struct/array) are deliberately excluded -- handing
 * their internal layout to arbitrary C would be unsafe and pointless. */
void check_extern_type(const char *t, int line, const char *what) {
    char *inner;
    if (type_wrap(t, &inner) == TW_PTR) {
        check_extern_type(inner, line, what);
        return;
    }
    if (is_num(t) || is_str(t) || is_bytes(t) || !strcmp(t, "bool") ||
        is_rawptr(t))
        return;
    cg_error(line,
             "extern fn %s type '%s' is not FFI-safe; only numeric "
             "types, bool, str, bytes, rawptr, and ptr[T] may cross an "
             "extern boundary",
             what, t);
}

/* The types a for-in over `it` binds: *t1 for its first name, *t2 for its
 * second (NULL with one name). A list gives its elements, bytes and a str
 * their bytes as ints; with two names those three bind the index first
 * (`for i, b in s`). A map binds key and value. 0 when `it` cannot be
 * iterated. Every pass that declares the loop's names (escape, MIR, move,
 * liveness, codegen) asks here, so they cannot disagree. */
int for_in_types(const char *it, int two, const char **t1, const char **t2) {
    *t1 = NULL;
    *t2 = NULL;
    const char *each = NULL;
    if (is_arr(it))
        each = arr_elem(it);
    else if (is_bytes(it) || is_str(it))
        each = "int";
    if (each) {
        *t1 = two ? "int" : each;
        *t2 = two ? each : NULL;
        return 1;
    }
    if (is_map(it)) {
        char *k, *v;
        map_kv(it, &k, &v);
        *t1 = k;
        *t2 = two ? v : NULL;
        return 1;
    }
    return 0;
}

/* "map[K]V" -> K and V (heap-allocated). Caller must pass a map type.
 * Values may be any type. */
void map_kv(const char *t, char **k, char **v) {
    /* the ']' that closes THIS map's key: a key written as a generic
     * instance (rejected later, as not a valid key) has brackets of its own */
    const char *close = t + 4;
    for (int depth = 0; *close; close++) {
        if (*close == '[')
            depth++;
        else if (*close == ']' && depth-- == 0)
            break;
    }
    size_t kl = (size_t)(close - (t + 4));
    char *kt = (char *)xmalloc(kl + 1);
    memcpy(kt, t + 4, kl);
    kt[kl] = '\0';
    *k = kt;
    *v = xstrdup(close + 1);
}

/* Valid map key types: integers, str, bool, enums. An enum is a plain
 * i32 scalar at runtime (ctype_of), so the existing fixed-size-blob map
 * key path (sl_map_new's kstr=0 case) handles it with no further
 * changes. */
int is_map_key(CG *cg, const char *t) {
    return is_int(t) || is_str(t) || !strcmp(t, "bool") ||
           (is_enum(cg, t) && !is_tagged_enum(cg, t));
}

int is_opt(const char *t) { return !strncmp(t, "opt[", 4); }
int is_result(const char *t) { return !strncmp(t, "result[", 7); }
int is_chan(const char *t) { return !strncmp(t, "chan[", 5); }
int is_join(const char *t) { return !strncmp(t, "join[", 5); }

char *type_lifetime(const char *t) {
    const char *s, *e;
    char *out;
    if (!t || t[0] != '&' || t[1] != '\'')
        return NULL;
    s = t + 2;
    e = s;
    while (*e && (isalnum((unsigned char)*e) || *e == '_'))
        e++;
    if (e == s)
        return NULL;
    out = (char *)xmalloc((size_t)(e - s) + 1);
    memcpy(out, s, (size_t)(e - s));
    out[e - s] = '\0';
    return out;
}

TypeWrap type_wrap(const char *t, char **inner) {
    *inner = NULL;
    if (t[0] == '&') {
        const char *p = t + 1;
        if (*p == '\'') {
            p++;
            while (*p && (isalnum((unsigned char)*p) || *p == '_'))
                p++;
            if (*p == ' ')
                p++;
        }
        if (!strncmp(p, "mut ", 4)) {
            *inner = xstrdup(p + 4);
            return TW_REFMUT;
        }
        *inner = xstrdup(p);
        return TW_REF;
    }
    if (t[0] == 'o' && !strncmp(t, "own ", 4)) {
        *inner = xstrdup(t + 4);
        return TW_OWN;
    }
    if (t[0] == 'g' && !strncmp(t, "gc ", 3)) {
        *inner = xstrdup(t + 3);
        return TW_GC;
    }
    if (t[0] == '*' && !strncmp(t, "*mut ", 5)) {
        *inner = xstrdup(t + 5);
        return TW_RAWMUT;
    }
    if (t[0] == '*' && t[1]) {
        *inner = xstrdup(t + 1);
        return TW_RAW;
    }
    if (!strncmp(t, "ptr[", 4)) {
        size_t n = strlen(t);
        if (n < 6 || t[n - 1] != ']')
            return TW_NONE;
        char *i = (char *)xmalloc(n - 4);
        memcpy(i, t + 4, n - 5);
        i[n - 5] = '\0';
        *inner = i;
        return TW_PTR;
    }
    return TW_NONE;
}

static int type_is_copy_uncached(CG *cg, const char *t);

int type_is_copy(CG *cg, const char *t) {
    void *hit = sv_get(&cg->copy_map, t);
    if (hit)
        return hit == SV_YES;
    int r = type_is_copy_uncached(cg, t);
    sv_put(&cg->copy_map, t, r ? SV_YES : SV_NO);
    return r;
}

static int type_is_copy_uncached(CG *cg, const char *t) {
    char *inner;
    TypeWrap w = type_wrap(t, &inner);
    if (w == TW_OWN || w == TW_REFMUT)
        return 0;
    if (w != TW_NONE)
        return 1;
    if (!strcmp(t, "arena") || !strcmp(t, "link"))
        return 0;
    if (is_arr(t) || is_map(t) || is_opt(t) || is_result(t) || is_chan(t) ||
        is_join(t) || is_mutex(t) || is_fn(t))
        return 1;
    if (struct_type_is_gc(cg, t))
        return 1;
    StructDef *sd = struct_find_canon(cg, t);
    if (!sd)
        return 1;
    for (int i = 0; i < sd->nfields; i++) {
        if (!type_is_copy(cg, sd->ftypes[i]))
            return 0;
    }
    return 1;
}

static int type_needs_drop_uncached(CG *cg, const char *t);

int type_needs_drop(CG *cg, const char *t) {
    void *hit = sv_get(&cg->drop_map, t);
    if (hit)
        return hit == SV_YES;
    int r = type_needs_drop_uncached(cg, t);
    sv_put(&cg->drop_map, t, r ? SV_YES : SV_NO);
    return r;
}

static int type_needs_drop_uncached(CG *cg, const char *t) {
    char *inner;
    TypeWrap w = type_wrap(t, &inner);
    if (w == TW_OWN)
        return 1;
    if (w != TW_NONE)
        return 0;
    if (!strcmp(t, "arena") || !strcmp(t, "link"))
        return 1;
    StructDef *sd = struct_find_canon(cg, t);
    if (!sd || sd->is_gc)
        return 0;
    for (int i = 0; i < sd->nfields; i++) {
        if (type_needs_drop(cg, sd->ftypes[i]))
            return 1;
    }
    return 0;
}

int type_is_boxable(CG *cg, const char *t) {
    char *inner;
    if (type_wrap(t, &inner) != TW_NONE)
        return 0;
    if (is_arr(t) || is_map(t) || is_opt(t) || is_result(t) || is_chan(t) ||
        is_join(t) ||
        is_str(t) || is_bytes(t) || is_rawptr(t) || !strcmp(t, "arena") ||
        is_wire(t) || is_until(t) || is_fault(t) || is_peer(t) ||
        is_trip(t) || is_link(t) || is_mutex(t) || is_fn(t))
        return 0;
    if (struct_type_is_gc(cg, t))
        return 0;
    if (map_type(t))
        return 1;
    return struct_find_canon(cg, t) != NULL;
}

int expr_addressable(Expr *e) {
    if (e->kind == EX_IDENT || e->kind == EX_FIELD || e->kind == EX_INDEX)
        return 1;
    return e->kind == EX_UNARY && !strcmp(e->as.unary.op, "*");
}

const char *expr_shared_ref_base(CG *cg, Expr *e) {
    while (e) {
        if (e->kind == EX_IDENT) {
            char *left = NULL, *right = NULL;
            if (split_dotted(e->as.ident.name, &left, &right) &&
                !import_try(cg, left)) {
                const char *bt = infer_ident_name(cg, left, e->line);
                char *bi = NULL;
                TypeWrap bw = type_wrap(bt, &bi);
                free(bi);
                if (bw == TW_REF)
                    return bt;
            }
            return NULL;
        }
        if (e->kind == EX_FIELD) {
            const char *bt = infer_type(cg, e->as.field.base);
            char *bi = NULL;
            TypeWrap bw = type_wrap(bt, &bi);
            free(bi);
            if (bw == TW_REF)
                return bt;
            if (bw == TW_GC || bw == TW_REFMUT ||
                (bw == TW_NONE && struct_type_is_gc(cg, bt)))
                return NULL;
            e = e->as.field.base;
            continue;
        }
        if (e->kind == EX_UNARY && !strcmp(e->as.unary.op, "*")) {
            const char *pt = infer_type(cg, e->as.unary.operand);
            char *pi = NULL;
            TypeWrap pw = type_wrap(pt, &pi);
            free(pi);
            if (pw == TW_REF)
                return pt;
            if (pw == TW_GC || pw == TW_REFMUT)
                return NULL;
            e = e->as.unary.operand;
            continue;
        }
        return NULL;
    }
    return NULL;
}

static const char *wrap_prefix(TypeWrap w, const char *inner) {
    switch (w) {
    case TW_REF:    return xasprintf("&%s", inner);
    case TW_REFMUT: return xasprintf("&mut %s", inner);
    case TW_OWN:    return xasprintf("own %s", inner);
    case TW_GC:     return xasprintf("gc %s", inner);
    case TW_PTR:    return xasprintf("ptr[%s]", inner);
    case TW_RAW:    return xasprintf("*%s", inner);
    case TW_RAWMUT: return xasprintf("*mut %s", inner);
    default:        return inner;
    }
}

static char *box_expr(CG *cg, const char *inner_slang, const char *ic,
                       TypeWrap w, char *expr) {
    /* The value first, then the box: see gen_ctor for why an
     * allocation must never be held in an unregistered C local while
     * an expression that can reach a safepoint runs. */
    if (w == TW_GC && codegen_get_mem_mode() == SL_MEM_MODE_TRITIER) {
        /* An RC block of T's type id: its type-table row drops and shares
           the fields, so releasing the last reference frees what the box
           holds (emit_tritier_type_table). */
        StructDef *sd = struct_find_canon(cg, inner_slang);
        return xasprintf(
            "({ %s _sl_bv = (%s); %s *_sl_b = (%s *)sl_rc_alloc(sizeof(%s), %d, 0u); "
            "*_sl_b = _sl_bv; _sl_b; })",
            ic, expr, ic, ic, ic, sd ? sd->type_id : 0);
    }
    if (w == TW_GC) {
        /* A box with GC-pointer fields must name its tracer, exactly
         * like a struct literal does: with NULL the collector keeps
         * the box but never walks into it, freeing live fields out
         * from under it (found via a `let g: gc Rec` conversion whose
         * list field came back wrong). Value structs have tracers too
         * (emitted with __attribute__((unused))); anything else keeps
         * NULL. */
        const char *trace = "NULL";
        StructDef *sd = struct_find_canon(cg, inner_slang);
        if (sd && struct_has_gc_fields(cg, sd))
            trace = xasprintf("sl_gc_trace_%s", mangle_struct(sd->canonical));
        return xasprintf(
            "({ %s _sl_bv = (%s); %s *_sl_b = (%s *)sl_gc_alloc(sizeof(%s), %s); "
            "*_sl_b = _sl_bv; _sl_b; })",
            ic, expr, ic, ic, ic, trace);
    }
    return xasprintf(
        "({ %s *_sl_b = (%s *)malloc(sizeof(%s)); "
        "if (!_sl_b) abort(); *_sl_b = (%s); _sl_b; })",
        ic, ic, ic, expr);
}

/* Is a value of this slang type a GC-managed heap pointer that a
 * precise stack scanner would need to treat as a root? Excludes
 * rawptr (foreign, never GC-owned -- see the README's C interop
 * safety notes) and every scalar type. `str` counts: it is always a
 * heap buffer (GC_strdup/sl_strdup), just a leaf one with no interior
 * pointers of its own to scan further. */
static int type_is_gc_ptr_uncached(CG *cg, const char *t) {
    char *inner;
    TypeWrap w = type_wrap(t, &inner);
    if (w == TW_GC)
        return 1;
    if (w != TW_NONE)
        return 0;
    if (is_rawptr(t) || is_wire(t) || is_until(t) || is_fault(t) ||
        is_peer(t) || is_trip(t) || is_link(t) || !strcmp(t, "arena"))
        return 0;
    if (is_fn(t))
        return 0; /* names code, never the heap -- nothing to trace */
    /* A result is always held by value: a C struct { ok, v, e }. It was
     * a heap object whenever a side held a GC pointer, so every ok()/
     * err() of a result[T, str] -- one per fallible call -- allocated.
     * Its pointers are rooted and traced through it instead, as a value
     * struct's fields are (type_has_gc_roots, gc_value_parts). */
    if (is_result(t) || is_opt(t))
        return 0;   /* an opt is held by value too: { has, v } */
    if (is_arr(t) || is_map(t) ||
        is_chan(t) || is_join(t) || is_mutex(t) || is_str(t) || is_bytes(t))
        return 1;
    StructDef *sd = struct_find_canon(cg, t);
    return sd && sd->is_gc;
}

int type_is_gc_ptr(CG *cg, const char *t) {
    if (!t)
        return 0;
    void *hit = sv_get(&cg->gc_ptr_map, t);
    if (hit)
        return hit == SV_YES;
    int r = type_is_gc_ptr_uncached(cg, t);
    sv_put(&cg->gc_ptr_map, t, r ? SV_YES : SV_NO);
    return r;
}

/* Does this struct type have at least one GC-pointer field? Every
 * GC-tracked slang type is represented as exactly one C pointer (see
 * ctype_of), so this is exactly "does this struct need a trace
 * function, or can its allocation sites pass a NULL tracer." Shared
 * between emit_struct_tracers (which only emits a tracer when this is
 * true) and every struct allocation call site (which needs the same
 * answer to know whether to reference that tracer or pass NULL). */
int struct_type_is_gc(CG *cg, const char *t) {
    StructDef *sd = struct_find_canon(cg, t);
    return sd && sd->is_gc;
}

const char *struct_access(CG *cg, const char *t) {
    char *inner;
    if (type_wrap(t, &inner) != TW_NONE)
        return "->";
    return struct_type_is_gc(cg, t) ? "->" : ".";
}

StructDef *struct_of_type(CG *cg, const char *t) {
    char *inner;
    if (type_wrap(t, &inner) != TW_NONE)
        return struct_find_canon(cg, inner);
    return struct_find_canon(cg, t);
}

static int type_has_gc_roots_rec(CG *cg, const char *t, const void **visiting,
                                 int nvisiting) {
    if (type_is_gc_ptr(cg, t))
        return 1;
    if (is_result(t)) {
        char *tv, *te;
        result_te(t, &tv, &te);
        return type_has_gc_roots_rec(cg, tv, visiting, nvisiting) ||
               type_has_gc_roots_rec(cg, te, visiting, nvisiting);
    }
    if (is_opt(t))
        return type_has_gc_roots_rec(cg, opt_inner(t), visiting, nvisiting);
    EnumDef *ed = enum_find_canon(cg, t);
    if (ed) {
        if (!ed->has_payload)
            return 0;
        for (int i = 0; i < nvisiting; i++)
            if (visiting[i] == ed)
                return 0;
        if (nvisiting == 64)
            return 1;
        visiting[nvisiting++] = ed;
        for (int v = 0; v < ed->nvariants; v++) {
            for (int f = 0; f < ed->v_ntypes[v]; f++) {
                if (type_has_gc_roots_rec(cg, ed->v_types[v][f], visiting,
                                          nvisiting))
                    return 1;
            }
        }
        return 0;
    }
    char *inner = NULL;
    /* An `own` box is malloc'd, but what it HOLDS may be live heap
     * (a str, a list in an `own Rec`): without this, an own-typed
     * local gets no LiveVar at all and is invisible to liveness, so
     * no safepoint ever roots it. Only value structs can sit in an
     * own box (type_is_boxable refuses the rest). */
    if (type_wrap(t, &inner) == TW_OWN) {
        StructDef *sd = struct_find_canon(cg, inner);
        return sd && !sd->is_gc && struct_has_gc_fields(cg, sd);
    }
    StructDef *sd = struct_find_canon(cg, t);
    if (!sd || sd->is_gc)
        return 0;
    for (int i = 0; i < nvisiting; i++)
        if (visiting[i] == sd)
            return 0;
    if (nvisiting == 64)
        return 1;
    visiting[nvisiting++] = sd;
    for (int j = 0; j < sd->nfields; j++)
        if (type_has_gc_roots_rec(cg, sd->ftypes[j], visiting, nvisiting))
            return 1;
    return 0;
}

int type_has_gc_roots(CG *cg, const char *t) {
    if (!t)
        return 0;
    void *hit = sv_get(&cg->gc_roots_map, t);
    if (hit)
        return hit == SV_YES;
    const void *visiting[64];
    int r = type_has_gc_roots_rec(cg, t, visiting, 0);
    sv_put(&cg->gc_roots_map, t, r ? SV_YES : SV_NO);
    return r;
}

/* Can a value of this type hold no GC pointer, by construction? Numbers,
 * bool, unit enums (an int32 ordinal), tagged enums whose payloads are all
 * pointer-free, and value structs made only of those.
 * A positive list on purpose: anything not named here, including types
 * type_has_gc_roots answers 0 for without proving it (a result of a value
 * struct, a runtime handle), keeps the word-by-word scan. */
static int type_is_pointer_free_rec(CG *cg, const char *t,
                                    const void **visiting, int nvisiting) {
    if (is_num(t) || !strcmp(t, "bool"))
        return 1;
    EnumDef *ed = enum_find_canon(cg, t);
    if (ed) {
        if (!ed->has_payload)
            return 1;
        for (int i = 0; i < nvisiting; i++)
            if (visiting[i] == ed)
                return 0;
        if (nvisiting == 64)
            return 0;
        visiting[nvisiting++] = ed;
        for (int v = 0; v < ed->nvariants; v++)
            for (int f = 0; f < ed->v_ntypes[v]; f++)
                if (!type_is_pointer_free_rec(cg, ed->v_types[v][f], visiting,
                                              nvisiting))
                    return 0;
        return 1;
    }
    StructDef *sd = struct_find_canon(cg, t);
    if (!sd || sd->is_gc)
        return 0;
    for (int i = 0; i < nvisiting; i++)
        if (visiting[i] == sd)
            return 0;
    if (nvisiting == 64)
        return 0;
    visiting[nvisiting++] = sd;
    for (int j = 0; j < sd->nfields; j++)
        if (!type_is_pointer_free_rec(cg, sd->ftypes[j], visiting, nvisiting))
            return 0;
    return 1;
}

int type_is_pointer_free(CG *cg, const char *t) {
    const void *visiting[64];
    return type_is_pointer_free_rec(cg, t, visiting, 0);
}

/* The flag a list, map, chan or join is built with for its elements
 * (runtime/sl_containers.c, sl_gc_mark_slot): 1 when they hold GC
 * pointers, SL_ELEM_NOPTR (2) when they provably hold none and are never
 * scanned, 0 when neither is known and every word is a candidate. */
#define CG_SL_ELEM_VAL 16 /* runtime/sl_mem.h SL_ELEM_VAL */

/* The element kind for an RC value (type_is_rc_value): SL_ELEM_VAL plus
 * the type's index in the program's element table, which is emitted once
 * every body is generated (emit_elem_ops_table); codegen_finish checks
 * that none was added after it. */
static int elem_val_kind(CG *cg, const char *t) {
    for (int i = 0; i < cg->n_elem_val; i++)
        if (!strcmp(cg->elem_val_types[i], t))
            return CG_SL_ELEM_VAL + i;
    if (cg->n_elem_val == cg->cap_elem_val) {
        cg->cap_elem_val = cg->cap_elem_val ? cg->cap_elem_val * 2 : 8;
        cg->elem_val_types = (char **)realloc(
            cg->elem_val_types, (size_t)cg->cap_elem_val * sizeof(char *));
        if (!cg->elem_val_types) {
            fprintf(stderr, "slang: out of memory\n");
            exit(1);
        }
    }
    cg->elem_val_types[cg->n_elem_val] = xstrdup(t);
    return CG_SL_ELEM_VAL + cg->n_elem_val++;
}

/* The C expression that allocates one gc struct for code generated outside
 * a struct literal (decoders). Under tritier it carries the struct's type id,
 * as gen_structlit's does: a raw block (sl_gc_alloc, type 0) has no drop, so
 * freeing it never released its fields -- every json.decode'd struct leaked
 * its strings. */
char *gc_struct_alloc_expr(CG *cg, StructDef *sd) {
    const char *sname = mangle_struct(sd->canonical);
    if (codegen_get_mem_mode() == SL_MEM_MODE_TRITIER)
        return xasprintf("(%s *)sl_rc_alloc(sizeof(%s), %d, %u)", sname, sname,
                         sd->type_id, sd->is_cyclic ? 2u /* SL_HDR_CYCLIC */ : 0u);
    const char *trace = struct_has_gc_fields(cg, sd)
                            ? xasprintf("sl_gc_trace_%s", sname)
                            : "NULL";
    return xasprintf("(%s *)sl_gc_alloc(sizeof(%s), %s)", sname, sname, trace);
}

int elem_trace_flag(CG *cg, const char *t) {
    if (codegen_get_mem_mode() == SL_MEM_MODE_TRITIER &&
        type_is_rc_managed(cg, t))
        return 3; /* SL_ELEM_RC */
    if (codegen_get_mem_mode() == SL_MEM_MODE_TRITIER &&
        type_is_rc_value(cg, t))
        return elem_val_kind(cg, t);
    if (type_has_gc_roots(cg, t))
        return 1;
    return type_is_pointer_free(cg, t) ? 2 : 0;
}

int struct_has_gc_fields(CG *cg, StructDef *sd) {
    /* A struct reached again while its own fields are being asked about
     * holds itself by value through a result (struct S { r: result[S,
     * int] }): a layout error emit_struct_body reports later. Answering
     * 0 for the inner visit lets the question finish so that diagnostic
     * is reached; since a result's classification asks about its sides'
     * fields, the walk would otherwise recurse until the compiler's own
     * stack overflowed. */
    enum { SL_GC_ROOTS_DEPTH = 64 };
    static StructDef *visiting[SL_GC_ROOTS_DEPTH];
    static int nvisiting = 0;
    for (int i = 0; i < nvisiting; i++)
        if (visiting[i] == sd)
            return 0;
    /* Deeper than any real program nests value structs: answer yes,
       the safe direction (traced, never freed early). */
    if (nvisiting == SL_GC_ROOTS_DEPTH)
        return 1;
    visiting[nvisiting++] = sd;
    int found = 0;
    for (int j = 0; j < sd->nfields && !found; j++)
        found = type_has_gc_roots(cg, sd->ftypes[j]);
    nvisiting--;
    return found;
}

static void append_gc_root_expr_guarded_rec(CG *cg, StrBuf *sb,
                                            const char *guard,
                                            const char *c_expr,
                                            const char *slang_t, int *wrote,
                                            const void **visiting,
                                            int nvisiting) {
    if (type_is_gc_ptr(cg, slang_t)) {
        if ((*wrote)++)
            sb_append(sb, ", ");
        if (guard)
            sb_append(sb, xasprintf("((%s) ? (void *)(%s) : NULL)", guard,
                                    c_expr));
        else
            sb_append(sb, xasprintf("(void *)%s", c_expr));
        return;
    }
    if (is_result(slang_t)) {
        /* Both sides: every constructor zero-fills the one it does not
         * set, and the collector ignores NULL. */
        char *tv, *te;
        result_te(slang_t, &tv, &te);
        append_gc_root_expr_guarded_rec(cg, sb, guard,
                                        xasprintf("%s.v", c_expr), tv, wrote,
                                        visiting, nvisiting);
        append_gc_root_expr_guarded_rec(cg, sb, guard,
                                        xasprintf("%s.e", c_expr), te, wrote,
                                        visiting, nvisiting);
        return;
    }
    if (is_opt(slang_t)) {
        /* none() zero-fills v, and the collector ignores NULL */
        append_gc_root_expr_guarded_rec(cg, sb, guard,
                                        xasprintf("%s.v", c_expr),
                                        opt_inner(slang_t), wrote, visiting,
                                        nvisiting);
        return;
    }
    EnumDef *ed = enum_find_canon(cg, slang_t);
    if (ed) {
        if (!ed->has_payload)
            return;
        for (int i = 0; i < nvisiting; i++)
            if (visiting[i] == ed)
                return;
        if (nvisiting == 64)
            return;
        visiting[nvisiting++] = ed;
        for (int v = 0; v < ed->nvariants; v++) {
            for (int f = 0; f < ed->v_ntypes[v]; f++) {
                const char *ft = ed->v_types[v][f];
                if (!type_has_gc_roots(cg, ft))
                    continue;
                char *vg = guard
                               ? xasprintf("(%s) && ((%s).tag == %d)", guard,
                                           c_expr, (int)ed->values[v])
                               : xasprintf("((%s).tag == %d)", c_expr,
                                           (int)ed->values[v]);
                char *fe = xasprintf("((%s).u.v%d._%d)", c_expr, v, f);
                append_gc_root_expr_guarded_rec(cg, sb, vg, fe, ft, wrote,
                                                visiting, nvisiting);
            }
        }
        return;
    }
    char *inner = NULL;
    if (type_wrap(slang_t, &inner) == TW_OWN) {
        StructDef *sd = struct_find_canon(cg, inner);
        free(inner);
        if (!sd || sd->is_gc || !struct_has_gc_fields(cg, sd))
            return;
        for (int i = 0; i < nvisiting; i++)
            if (visiting[i] == sd)
                return;
        if (nvisiting == 64)
            return;
        visiting[nvisiting++] = sd;
        char *g2 = guard ? xasprintf("(%s) && (%s)", guard, c_expr)
                         : xasprintf("(%s)", c_expr);
        for (int j = 0; j < sd->nfields; j++) {
            if (!type_has_gc_roots(cg, sd->ftypes[j]))
                continue;
            append_gc_root_expr_guarded_rec(
                cg, sb, g2,
                xasprintf("%s->%s", c_expr, sanitize_ident(sd->fields[j])),
                sd->ftypes[j], wrote, visiting, nvisiting);
        }
        return;
    }
    StructDef *sd = struct_find_canon(cg, slang_t);
    if (!sd || sd->is_gc)
        return;
    for (int i = 0; i < nvisiting; i++)
        if (visiting[i] == sd)
            return;
    if (nvisiting == 64)
        return;
    visiting[nvisiting++] = sd;
    for (int j = 0; j < sd->nfields; j++) {
        if (!type_has_gc_roots(cg, sd->ftypes[j]))
            continue;
        append_gc_root_expr_guarded_rec(
            cg, sb, guard,
            xasprintf("%s.%s", c_expr, sanitize_ident(sd->fields[j])),
            sd->ftypes[j], wrote, visiting, nvisiting);
    }
}

static void append_gc_root_expr_guarded(CG *cg, StrBuf *sb, const char *guard,
                                        const char *c_expr,
                                        const char *slang_t, int *wrote) {
    const void *visiting[64];
    append_gc_root_expr_guarded_rec(cg, sb, guard, c_expr, slang_t, wrote,
                                    visiting, 0);
}

static void append_gc_root_expr(CG *cg, StrBuf *sb, const char *c_expr,
                                const char *slang_t, int *wrote) {
    append_gc_root_expr_guarded(cg, sb, NULL, c_expr, slang_t, wrote);
}

/* The roots a C expression of slang type `slang_t` holds, appended to a
 * root array: itself if it is a GC pointer, each GC pointer inside it if
 * it is a value struct (recursively), nothing otherwise. Pairs with
 * count_gc_root_exprs, which counts exactly what this appends. */
void append_gc_roots_of(CG *cg, StrBuf *sb, const char *c_expr,
                        const char *slang_t, int *wrote) {
    append_gc_root_expr(cg, sb, c_expr, slang_t, wrote);
}

static int count_gc_root_exprs_rec(CG *cg, const char *slang_t,
                                   const void **visiting, int nvisiting) {
    if (type_is_gc_ptr(cg, slang_t))
        return 1;
    if (is_result(slang_t)) {
        char *tv, *te;
        result_te(slang_t, &tv, &te);
        return count_gc_root_exprs_rec(cg, tv, visiting, nvisiting) +
               count_gc_root_exprs_rec(cg, te, visiting, nvisiting);
    }
    if (is_opt(slang_t))
        return count_gc_root_exprs_rec(cg, opt_inner(slang_t), visiting,
                                       nvisiting);
    EnumDef *ed = enum_find_canon(cg, slang_t);
    if (ed) {
        if (!ed->has_payload)
            return 0;
        for (int i = 0; i < nvisiting; i++)
            if (visiting[i] == ed)
                return 0;
        if (nvisiting == 64)
            return 0;
        visiting[nvisiting++] = ed;
        int n = 0;
        for (int v = 0; v < ed->nvariants; v++) {
            for (int f = 0; f < ed->v_ntypes[v]; f++) {
                if (type_has_gc_roots(cg, ed->v_types[v][f]))
                    n += count_gc_root_exprs_rec(cg, ed->v_types[v][f],
                                                 visiting, nvisiting);
            }
        }
        return n;
    }
    char *inner = NULL;
    if (type_wrap(slang_t, &inner) == TW_OWN) {
        StructDef *sd = struct_find_canon(cg, inner);
        free(inner);
        if (!sd || sd->is_gc || !struct_has_gc_fields(cg, sd))
            return 0;
        for (int i = 0; i < nvisiting; i++)
            if (visiting[i] == sd)
                return 0;
        if (nvisiting == 64)
            return 0;
        visiting[nvisiting++] = sd;
        int n = 0;
        for (int j = 0; j < sd->nfields; j++) {
            if (type_has_gc_roots(cg, sd->ftypes[j]))
                n += count_gc_root_exprs_rec(cg, sd->ftypes[j], visiting,
                                             nvisiting);
        }
        return n;
    }
    StructDef *sd = struct_find_canon(cg, slang_t);
    if (!sd || sd->is_gc)
        return 0;
    for (int i = 0; i < nvisiting; i++)
        if (visiting[i] == sd)
            return 0;
    if (nvisiting == 64)
        return 0;
    visiting[nvisiting++] = sd;
    int n = 0;
    for (int j = 0; j < sd->nfields; j++) {
        if (type_has_gc_roots(cg, sd->ftypes[j]))
            n += count_gc_root_exprs_rec(cg, sd->ftypes[j], visiting,
                                         nvisiting);
    }
    return n;
}

int count_gc_root_exprs(CG *cg, const char *slang_t) {
    const void *visiting[64];
    return count_gc_root_exprs_rec(cg, slang_t, visiting, 0);
}

/* A variable escape analysis kept on the stack (`let x = Outer { ... }`
 * that never leaves the function) points at a stack slot, not a heap
 * object. Rooting the pointer roots nothing -- the collector ignores
 * addresses it never allocated -- so the heap objects its FIELDS hold (a
 * list, a string, another gc struct) would be freed while the variable is
 * still in use. Root the fields instead, as a by-value struct's are.
 *
 * Returns the type whose contents are the roots, or NULL when `v` is not a
 * stack box or holds nothing the collector owns. */
static const char *stack_box_pointee(CG *cg, VarSym *v) {
    if (!v || !v->stack)
        return NULL;
    char *inner;
    TypeWrap w = type_wrap(v->slang, &inner);
    if (w == TW_GC)
        return type_has_gc_roots(cg, inner) ? inner : NULL;
    if (w == TW_NONE && struct_type_is_gc(cg, v->slang))
        return v->slang;
    return NULL;
}

/* The roots of the pointee of a stack-boxed variable: the gc-pointer
 * fields of a gc struct (the struct itself is not a root, it is on the
 * stack), or whatever a by-value `gc T` payload holds. */
static void stack_box_roots(CG *cg, StrBuf *sb, const char *c_name,
                            const char *pointee, int *wrote, int *count) {
    const char *expr = xasprintf("(*%s)", c_name);
    StructDef *sd = struct_find_canon(cg, pointee);
    if (sd && sd->is_gc) {
        for (int j = 0; j < sd->nfields; j++) {
            if (!type_has_gc_roots(cg, sd->ftypes[j]))
                continue;
            const char *fe = xasprintf("%s.%s", expr,
                                       sanitize_ident(sd->fields[j]));
            if (sb)
                append_gc_root_expr(cg, sb, fe, sd->ftypes[j], wrote);
            *count += count_gc_root_exprs(cg, sd->ftypes[j]);
        }
        return;
    }
    if (sb)
        append_gc_root_expr(cg, sb, expr, pointee, wrote);
    *count += count_gc_root_exprs(cg, pointee);
}

void append_named_gc_roots(CG *cg, StrBuf *sb, const char *name, int *wrote) {
    VarSym *v = var_find(cg, name);
    const char *t = v ? v->slang : NULL;
    char *c_name = sanitize_ident(name);
    /* An `own` box is malloc'd, so rooting the box pointer roots
     * nothing -- the collector ignores addresses it never allocated.
     * But the box's FIELDS may hold live heap objects (a str, a list
     * in an `own Rec`), which a collection between uses would free
     * while the box is still live. Root the fields through the box
     * instead, the same way a stack box roots its pointee's. Only
     * value structs can sit in an own box (type_is_boxable refuses
     * everything else), so `->field` is always the right shape.
     * Checked before the stack-box case below on purpose: a box is a
     * box no matter what flag escape analysis left on the binding. */
    if (t) {
        char *inner = NULL;
        if (type_wrap(t, &inner) == TW_OWN) {
            StructDef *sd = struct_find_canon(cg, inner);
            free(inner);
            if (sd && !sd->is_gc && struct_has_gc_fields(cg, sd)) {
                const char *grd = NULL;
                if (v && v->defer_id >= 0)
                    grd = xasprintf("_sl_def_act_%d", v->defer_id);
                else if (v && v->drop)
                    grd = xasprintf("_sl_d_%s", c_name);
                append_gc_root_expr_guarded(cg, sb, grd, c_name, t, wrote);
                return;
            }
        }
        free(inner);
    }
    if (v && v->stack) {
        const char *boxed = stack_box_pointee(cg, v);
        int count = 0;
        if (boxed)
            stack_box_roots(cg, sb, c_name, boxed, wrote, &count);
        return;
    }
    if (t && type_has_gc_roots(cg, t) && !type_is_gc_ptr(cg, t)) {
        const char *grd = NULL;
        if (v && v->defer_id >= 0)
            grd = xasprintf("_sl_def_act_%d", v->defer_id);
        else if (v && v->drop)
            grd = xasprintf("_sl_d_%s", c_name);
        append_gc_root_expr_guarded(cg, sb, grd, c_name, t, wrote);
    } else {
        if ((*wrote)++)
            sb_append(sb, ", ");
        sb_append(sb, xasprintf("(void *)%s", c_name));
    }
}

int count_named_gc_roots(CG *cg, const char *name) {
    VarSym *v = var_find(cg, name);
    /* Own-box first, for the same reason as above: a box is a box no
     * matter the flag. Mirror of the emit branch: count exactly what
     * it emits, or the root array overruns. */
    if (v) {
        char *inner = NULL;
        if (type_wrap(v->slang, &inner) == TW_OWN) {
            StructDef *sd = struct_find_canon(cg, inner);
            free(inner);
            if (sd && !sd->is_gc && struct_has_gc_fields(cg, sd))
                return count_gc_root_exprs(cg, v->slang);
        }
        free(inner);
    }
    if (v && v->stack) {
        const char *boxed = stack_box_pointee(cg, v);
        int count = 0;
        if (boxed)
            stack_box_roots(cg, NULL, sanitize_ident(name), boxed, NULL,
                            &count);
        return count;
    }
    if (v && type_has_gc_roots(cg, v->slang) && !type_is_gc_ptr(cg, v->slang))
        return count_gc_root_exprs(cg, v->slang);
    return 1;
}

/* "opt[T]" -> T (heap-allocated). Caller must pass an opt type. */
char *opt_inner(const char *t) {
    size_t n = strlen(t);
    char *inner = (char *)xmalloc(n - 4);
    memcpy(inner, t + 4, n - 5);
    inner[n - 5] = '\0';
    return inner;
}

/* "chan[T]" -> T (heap-allocated). Caller must pass a chan type. */
char *chan_elem(const char *t) {
    size_t n = strlen(t);
    char *inner = (char *)xmalloc(n - 5);
    memcpy(inner, t + 5, n - 6);
    inner[n - 6] = '\0';
    return inner;
}

char *join_elem(const char *t) {
    return chan_elem(t);
}

/* "result[T,E]" -> T and E (heap-allocated). */
void result_te(const char *t, char **tv, char **ev) {
    /* the comma between the two types, not one inside a generic
     * instance's own arguments: result[Pair[int,str],str] */
    const char *comma = t + 7;
    for (int depth = 0; *comma; comma++) {
        if (*comma == '[' || *comma == '(')
            depth++;
        else if (*comma == ']' || *comma == ')')
            depth--;
        else if (*comma == ',' && depth == 0)
            break;
    }
    size_t tl = (size_t)(comma - (t + 7));
    char *a = (char *)xmalloc(tl + 1);
    memcpy(a, t + 7, tl);
    a[tl] = '\0';
    *tv = a;
    size_t el = strlen(comma + 1) - 1; /* strip trailing ']' */
    char *b = (char *)xmalloc(el + 1);
    memcpy(b, comma + 1, el);
    b[el] = '\0';
    *ev = b;
}

/* "[T]" -> "T" (heap-allocated). Caller must pass an array type. */
char *arr_elem(const char *t) {
    size_t n = strlen(t);
    char *inner = (char *)xmalloc(n - 1);
    memcpy(inner, t + 1, n - 2);
    inner[n - 2] = '\0';
    return inner;
}

/* Can a value of slang type `src` be assigned where `dst` is expected?
 * Widening within the int family and toward floats is implicit;
 * narrowing and sign changes require an explicit cast (`as`). */
int can_assign(const char *dst, const char *src) {
    if (!strcmp(dst, src))
        return 1;
    if (is_int(dst) && is_int(src))
        return int_rank(dst) > int_rank(src) &&
               !(is_signed_int(src) && !is_signed_int(dst));
    if (!strcmp(dst, "float"))
        return !strcmp(src, "f32") || is_int(src);
    if (!strcmp(dst, "f32") && is_int(src))
        return 1;
    char *di, *si;
    TypeWrap dw = type_wrap(dst, &di);
    TypeWrap sw = type_wrap(src, &si);
    if (dw == sw && dw != TW_NONE && di && si && !strcmp(di, si))
        return 1;
    if (dw == TW_REF && sw == TW_REFMUT && !strcmp(di, si))
        return 1;
    if (dw == TW_PTR &&
        (sw == TW_REFMUT || sw == TW_OWN || sw == TW_RAWMUT || sw == TW_PTR) &&
        !strcmp(di, si))
        return 1;
    if (dw == TW_RAW &&
        (sw == TW_REF || sw == TW_REFMUT || sw == TW_RAW || sw == TW_RAWMUT ||
         sw == TW_PTR) &&
        !strcmp(di, si))
        return 1;
    if (dw == TW_RAWMUT &&
        (sw == TW_REFMUT || sw == TW_OWN || sw == TW_RAWMUT || sw == TW_PTR) &&
        !strcmp(di, si))
        return 1;
    if (is_rawptr(dst) && sw != TW_NONE)
        return 1;
    return 0;
}

/* Value of an integer literal expression (handles unary minus).
 *
 * A literal above i64's range reports NO value: its stored bits are a
 * u64 pattern, so handing them back as a long long would let the
 * literal-fitting path in value_assignable below see -1 and cheerfully
 * accept `let x: int = 18446744073709551615`. Declining here leaves
 * ordinary u64 -> int assignability to reject it. */
int int_literal_value(Expr *e, long long *out) {
    if (e->kind == EX_INT) {
        if (e->as.int_lit.big_u64)
            return 0;
        *out = e->as.int_lit.value;
        return 1;
    }
    if (e->kind == EX_UNARY && !strcmp(e->as.unary.op, "-") &&
        e->as.unary.operand->kind == EX_INT) {
        if (e->as.unary.operand->as.int_lit.big_u64)
            return 0;
        *out = -e->as.unary.operand->as.int_lit.value;
        return 1;
    }
    return 0;
}

int fits_in(const char *t, long long v) {
    if (!strcmp(t, "i8"))  return v >= -128 && v <= 127;
    if (!strcmp(t, "u8"))  return v >= 0 && v <= 255;
    if (!strcmp(t, "i16")) return v >= -32768 && v <= 32767;
    if (!strcmp(t, "u16")) return v >= 0 && v <= 65535;
    if (!strcmp(t, "i32")) return v >= -2147483648LL && v <= 2147483647LL;
    if (!strcmp(t, "u32")) return v >= 0 && v <= 4294967295LL;
    if (!strcmp(t, "u64")) return v >= 0;
    return 1; /* i64 / int: full long long range */
}

/* Assignability including literal-fitting: an integer literal may
 * initialize/pass to any int width it fits in, and a float literal may
 * initialize an f32. */
int value_assignable(const char *dst, Expr *src, const char *srct) {
    if (can_assign(dst, srct))
        return 1;
    long long v;
    if (is_int(dst) && is_int(srct) && int_literal_value(src, &v) &&
        fits_in(dst, v))
        return 1;
    if (!strcmp(dst, "f32") && src->kind == EX_FLOAT)
        return 1;
    char *di, *si;
    TypeWrap dw = type_wrap(dst, &di);
    TypeWrap sw = type_wrap(srct, &si);
    if ((dw == TW_OWN || dw == TW_GC) && value_assignable(di, src, srct))
        return 1;
    if (sw != TW_NONE && (can_assign(dst, si) || !strcmp(dst, si)))
        return 1;
    return 0;
}

/* Arithmetic result type: doubles dominate, then f32 (mixed with ints
 * promotes to double), then the widest int; ties between signed and
 * unsigned of the same width resolve to unsigned (C semantics). */
const char *promote(const char *lt, const char *rt) {
    if (!strcmp(lt, "float") || !strcmp(rt, "float"))
        return "float";
    if (!strcmp(lt, "f32") && !strcmp(rt, "f32"))
        return "f32";
    if (is_flt(lt) || is_flt(rt))
        return "float";
    int rl = int_rank(lt), rr = int_rank(rt);
    if (rl > rr)
        return lt;
    if (rr > rl)
        return rt;
    if (is_signed_int(lt) == is_signed_int(rt))
        return lt;
    return is_signed_int(lt) ? rt : lt;
}

/* Insert a C cast when the slang types differ (compatibility is
 * guaranteed by value_assignable/can_assign upstream). */
char *maybe_cast(CG *cg, const char *dst, const char *src,
                        char *expr) {
    if (!strcmp(dst, src))
        return expr;
    char *di, *si;
    TypeWrap dw = type_wrap(dst, &di);
    TypeWrap sw = type_wrap(src, &si);
    if (dw == TW_OWN || dw == TW_GC) {
        char *inner_expr = maybe_cast(cg, di, src, expr);
        return box_expr(cg, di, ctype_of(cg, di), dw, inner_expr);
    }
    if (sw != TW_NONE && (can_assign(dst, si) || !strcmp(dst, si)))
        return xasprintf("(*(%s))", expr);
    if (dw == sw && dw != TW_NONE && di && si && !strcmp(di, si))
        return expr;
    if (dw == TW_REF && sw == TW_REFMUT && !strcmp(di, si))
        return expr;
    if (dw == TW_PTR &&
        (sw == TW_REFMUT || sw == TW_OWN || sw == TW_RAWMUT || sw == TW_PTR) &&
        !strcmp(di, si))
        return xasprintf("(%s)(%s)", ctype_of(cg, dst), expr);
    return xasprintf("(%s)(%s)", ctype_of(cg, dst), expr);
}

const char *opt_cname(CG *cg, const char *inner) {
    for (int i = 0; i < cg->opts.count; i++) {
        if (!strcmp(cg->opts.items[i].inner, inner))
            return cg->opts.items[i].cname;
    }
    if (cg->opts.count == cg->opts.cap) {
        cg->opts.cap = cg->opts.cap ? cg->opts.cap * 2 : 8;
        cg->opts.items = (OptInst *)xrealloc(
            cg->opts.items, cg->opts.cap * sizeof(OptInst));
    }
    OptInst *o = &cg->opts.items[cg->opts.count++];
    o->inner = xstrdup(inner);
    o->cname = xasprintf("sl_opt_%s", sanitize_pkg(inner));
    o->body_state = 0;
    o->is_native = 0;
    return o->cname;
}

/* C typedef name for a distinct result[T,E] instantiation. */
const char *res_cname(CG *cg, const char *tv, const char *te) {
    char kbuf[256];
    char *key = sv_pair_key(kbuf, sizeof kbuf, tv, te);
    void *hit = sv_get(&cg->res_map, key);
    if (hit) {
        if (key != kbuf)
            free(key);
        return cg->res.items[(size_t)((uintptr_t)hit - 1)].cname;
    }
    if (cg->res.count == cg->res.cap) {
        cg->res.cap = cg->res.cap ? cg->res.cap * 2 : 8;
        cg->res.items = (ResInst *)xrealloc(
            cg->res.items, cg->res.cap * sizeof(ResInst));
    }
    ResInst *r = &cg->res.items[cg->res.count++];
    r->tv = xstrdup(tv);
    r->te = xstrdup(te);
    r->cname =
        xasprintf("sl_res_%s_%s", sanitize_pkg(tv), sanitize_pkg(te));
    r->body_state = 0;
    r->is_native = 0;
    sv_put(&cg->res_map, key, (void *)(uintptr_t)cg->res.count);
    if (key != kbuf)
        free(key);
    return r->cname;
}

const char *res_access(CG *cg, const char *t) {
    return type_is_gc_ptr(cg, t) ? "->" : ".";
}

/* Args-struct + trampoline names for a spawned target, shared by
 * every 'spawn' call site targeting the same function. */
static unsigned long long fnv64(const char *s);

SpawnShape *spawn_shape_for(CG *cg, FuncSig *sig) {
    for (int i = 0; i < cg->spawns.count; i++) {
        if (cg->spawns.items[i].fntype)
            continue;
        /* Two instances of one generic function share (pkg, name) and
         * differ only in their parameter types -- which is exactly what
         * this shape's args struct is made of, so they must not share
         * one. Identity of the signature is the key for an instance;
         * name still is for everything else, so an ordinary function
         * spawned from two call sites keeps sharing one trampoline. */
        if (sig->inst_key || cg->spawns.items[i].sig->inst_key) {
            if (cg->spawns.items[i].sig == sig)
                return &cg->spawns.items[i];
            continue;
        }
        if (!strcmp(cg->spawns.items[i].pkg, sig->pkg) &&
            !strcmp(cg->spawns.items[i].name, sig->name))
            return &cg->spawns.items[i];
    }
    if (cg->spawns.count == cg->spawns.cap) {
        cg->spawns.cap = cg->spawns.cap ? cg->spawns.cap * 2 : 8;
        cg->spawns.items = (SpawnShape *)xrealloc(
            cg->spawns.items, cg->spawns.cap * sizeof(SpawnShape));
    }
    SpawnShape *s = &cg->spawns.items[cg->spawns.count++];
    s->pkg = sig->pkg;
    s->name = sig->name;
    s->fntype = NULL;
    s->sig = sig;
    /* An instance's C names carry its own hash, the same one mangle_sig
     * gives its function, so two instances never collide here either.
     * A non-generic function keeps the name it always had, so the
     * generated C for every existing program is unchanged. */
    char *base = sig->inst_key
                     ? xasprintf("%s_%s__g%016llx", sanitize_pkg(sig->pkg),
                                 sanitize_ident(sig->name),
                                 (unsigned long long)fnv64(sig->inst_key))
                     : xasprintf("%s_%s", sanitize_pkg(sig->pkg),
                                 sanitize_ident(sig->name));
    s->sname = xasprintf("sl_spawn_args_%s", base);
    s->tname = xasprintf("sl_spawn_tramp_%s", base);
    s->has_tracer = 1;
    return s;
}

/* If this spawn targets a function VALUE rather than a named function,
 * the value's fn type; otherwise NULL. A spawned value needs no less
 * information than a spawned name -- the trampoline only ever used the
 * name to know the SIGNATURE, which the fn type carries in full. */
const char *spawn_fn_type(CG *cg, Expr *call) {
    char *left, *right;
    const char *name;
    if (call->kind != EX_CALL)
        return NULL;
    if (call->as.call.callee)
        return infer_type(cg, call->as.call.callee);
    name = call->as.call.name;
    if (split_dotted(name, &left, &right)) {
        /* `obj.field(...)` where field holds a function value. Only a
         * STRUCT receiver qualifies: `pkg.func(...)` names a function
         * directly and keeps the named path, which emits a direct call
         * rather than an indirect one. */
        VarSym *v;
        StructDef *sd;
        if (import_try(cg, left))
            return NULL;
        v = var_find(cg, left);
        if (!v)
            return NULL;
        sd = struct_of_type(cg, v->slang);
        if (!sd)
            return NULL;
        for (int i = 0; i < sd->nfields; i++) {
            if (!strcmp(sd->fields[i], right) && is_fn(sd->ftypes[i]))
                return sd->ftypes[i];
        }
        return NULL;
    }
    return fn_var_type(cg, name);
}

/* Shape for spawning a function value: keyed by the fn TYPE, because
 * that is all a trampoline needs and every value of one type can share
 * a single trampoline. The target itself travels in the args struct. */
SpawnShape *spawn_shape_for_fn(CG *cg, const char *fntype) {
    for (int i = 0; i < cg->spawns.count; i++) {
        if (cg->spawns.items[i].fntype &&
            !strcmp(cg->spawns.items[i].fntype, fntype))
            return &cg->spawns.items[i];
    }
    if (cg->spawns.count == cg->spawns.cap) {
        cg->spawns.cap = cg->spawns.cap ? cg->spawns.cap * 2 : 8;
        cg->spawns.items = (SpawnShape *)xrealloc(
            cg->spawns.items, cg->spawns.cap * sizeof(SpawnShape));
    }
    SpawnShape *s = &cg->spawns.items[cg->spawns.count++];
    s->pkg = (char *)"";
    s->name = (char *)"<function value>";
    s->fntype = xstrdup(fntype);
    s->sig = NULL; /* recovered from fntype instead */
    s->sname = xasprintf("sl_spawn_argsv_%d", cg->spawns.count - 1);
    s->tname = xasprintf("sl_spawn_trampv_%d", cg->spawns.count - 1);
    s->has_tracer = 1;
    return s;
}

FuncSig *spawn_target(CG *cg, Expr *call, int line) {
    if (call->kind != EX_CALL)
        cg_error(line, "'spawn' requires a function call");
    const char *name = call->as.call.name;
    const char *sft = spawn_fn_type(cg, call);
    if (sft) {
        if (!is_fn(sft))
            cg_error(line, "'spawn' target is not callable (type %s)", sft);
        FuncSig *vs = fn_sig_of_type(cg, sft, name, line);
        if (call->as.call.nargs != vs->nparams)
            cg_error(line,
                     "function '%s' expects %d argument(s), got %d", name,
                     vs->nparams, call->as.call.nargs);
        return vs;
    }
    if (is_builtin_name(name))
        cg_error(line, "'spawn' cannot target a builtin function");
    FuncSig *sig;
    char *left, *right;
    if (split_dotted(name, &left, &right)) {
        const char *pkg = import_try(cg, left);
        if (!pkg)
            cg_error(line,
                     "'spawn' does not support methods yet (only "
                     "plain functions and pkg.func calls)");
        if (is_native_pkg(cg, pkg))
            cg_error(line,
                     "'spawn' cannot target a native package "
                     "function directly; wrap it in a plain "
                     "function and spawn that instead");
        sig = sig_find_in(cg, pkg, right);
        /* A generic function resolves the same way here as at any other
         * call site: from the arguments. Once unified it is one concrete
         * instance with its own C symbol, which is all spawn ever needed
         * -- what it cannot take is a template, and a call that named one
         * without fixing its parameters errors inside generic_call_sig. */
        if (!sig)
            sig = generic_call_sig(cg, pkg, right, call);
        if (!sig)
            cg_error(line, "package '%s' has no function '%s'%s", pkg, right,
                     suggest_function(cg, pkg, right));
        if (!sig->is_pub)
            cg_error(line,
                     "function '%s' is not exported from package "
                     "'%s' (add 'pub' to export it)",
                     right, pkg);
    } else {
        sig = sig_find_in(cg, cg->cur_pkg, name);
        if (!sig)
            sig = generic_call_sig(cg, cg->cur_pkg, name, call);
        if (!sig)
            cg_error(line, "call to undefined function '%s'%s", name,
                     suggest_function(cg, NULL, name));
    }
    if (call->as.call.nargs != sig->nparams)
        cg_error(line, "function '%s' expects %d argument(s), got %d",
                 name, sig->nparams, call->as.call.nargs);
    return sig;
}

void var_scope_reset(CG *cg) {
    cg->vars.count = 0;
    cg->var_scope_sp = 0;
}

void var_scope_push(CG *cg) {
    if (cg->var_scope_sp == cg->var_scope_cap) {
        cg->var_scope_cap = cg->var_scope_cap ? cg->var_scope_cap * 2 : 8;
        cg->var_scopes = (int *)xrealloc(cg->var_scopes,
                                         (size_t)cg->var_scope_cap * sizeof(int));
    }
    cg->var_scopes[cg->var_scope_sp++] = cg->vars.count;
}

void var_scope_pop(CG *cg) {
    if (cg->var_scope_sp <= 0) {
        cg->vars.count = 0;
        return;
    }
    cg->vars.count = cg->var_scopes[--cg->var_scope_sp];
}

void var_redecl_check(CG *cg, const char *name, int line) {
    int start = cg->var_scope_sp ? cg->var_scopes[cg->var_scope_sp - 1] : 0;
    for (int i = start; i < cg->vars.count; i++) {
        if (!strcmp(cg->vars.items[i].name, name))
            cg_error(line, "redeclaration of '%s' in the same scope", name);
    }
}

void var_push(CG *cg, const char *name, const char *slang) {
    if (cg->vars.count == cg->vars.cap) {
        cg->vars.cap = cg->vars.cap ? cg->vars.cap * 2 : 16;
        cg->vars.items =
            (VarSym *)xrealloc(cg->vars.items, cg->vars.cap * sizeof(VarSym));
    }
    cg->vars.items[cg->vars.count].name = (char *)name;
    cg->vars.items[cg->vars.count].slang = slang;
    cg->vars.items[cg->vars.count].ctype = ctype_of(cg, slang);
    cg->vars.items[cg->vars.count].drop = slang ? type_needs_drop(cg, slang) : 0;
    cg->vars.items[cg->vars.count].rc_owned = 0;
    cg->vars.items[cg->vars.count].stack = 0;
    cg->vars.items[cg->vars.count].moved = 0;
    cg->vars.items[cg->vars.count].scope_depth = cg->var_scope_sp;
    cg->vars.items[cg->vars.count].defer_id = -1;
    cg->vars.count++;
}

VarSym *var_find(CG *cg, const char *name) {
    char c0 = name[0];
    for (int i = cg->vars.count - 1; i >= 0; i--) {
        if (cg->vars.items[i].name[0] == c0 &&
            !strcmp(cg->vars.items[i].name, name))
            return &cg->vars.items[i];
    }
    return NULL;
}

void expr_tmp_register(CG *cg, Expr *e, const char *name, const char *type) {
    if (cg->expr_tmps.count == cg->expr_tmps.cap) {
        cg->expr_tmps.cap = cg->expr_tmps.cap ? cg->expr_tmps.cap * 2 : 16;
        cg->expr_tmps.items = (ExprTmp *)xrealloc(
            cg->expr_tmps.items, cg->expr_tmps.cap * sizeof(ExprTmp));
    }
    cg->expr_tmps.items[cg->expr_tmps.count].key = e;
    cg->expr_tmps.items[cg->expr_tmps.count].name = (char *)name;
    cg->expr_tmps.items[cg->expr_tmps.count].type = type;
    cg->expr_tmps.count++;
}

static const ExprTmp *expr_tmp_entry(CG *cg, Expr *e) {
    for (int i = cg->expr_tmps.count - 1; i >= 0; i--) {
        if (cg->expr_tmps.items[i].key == e)
            return &cg->expr_tmps.items[i];
    }
    return NULL;
}

const char *expr_tmp_find(CG *cg, Expr *e) {
    const ExprTmp *t = expr_tmp_entry(cg, e);
    return t ? t->name : NULL;
}

/* A pending sibling's type: the one it was sequenced with, else (never
 * registered, which the root-list loop reports) its inferred one. In
 * Row{cells: [some(7)], label: some(f())}, f()'s safepoint runs under
 * label's opt[str]; re-inferring cells there typed some(7) as opt[str]. */
static const char *pending_type(CG *cg, Expr *p) {
    const ExprTmp *t = expr_tmp_entry(cg, p);
    return t ? t->type : infer_type(cg, p);
}

/* Evaluates one already-generated C expression (`text`, of C type
 * `ctype`) into its own named temporary via a real, ordered C
 * statement appended to *prelude -- guaranteeing left-to-right
 * evaluation among a group of `seq_id` siblings, unlike embedding raw
 * expression text directly into one fused C expression, where C
 * leaves the relative order between sub-expressions of a function
 * call, an aggregate initializer, or a binary operator unspecified
 * (Tier 10's liveness pass assumes left-to-right order; this is what
 * makes that assumption actually true of the generated C, not just of
 * the analysis).
 *
 * Called once per sibling, in source (left-to-right) order, as each
 * is generated -- not once in a batch after all siblings already
 * exist. That ordering is load-bearing, not stylistic: Tier 10's
 * liveness pass (process_children_reverse, shared by EX_BINARY/
 * EX_INDEX/EX_SLICE/EX_LIST/EX_MAPLIT/EX_STRUCTLIT/EX_CALL alike --
 * see liveness.c) can mark any earlier sibling as a "pending" value a
 * LATER sibling's own nested call-site safepoint bracket must protect
 * (`[mk_a(), mk_b()]`: mk_b()'s own bracket needs mk_a()'s temp), and
 * a bare-identifier sibling needs the same protection via
 * ambient_root_push even though liveness.c itself doesn't pending-
 * track it (`combine(xs, baz())`: baz() needs xs's temp too -- see
 * gen_call's own comment on this). Both only work if the earlier
 * sibling's temp already exists and is registered by the time the
 * later sibling is generated, which requires the caller to interleave
 * generation with calls to this function, one sibling at a time.
 *
 * `expr_node` is the source Expr this temp materializes (registered
 * via expr_tmp_register and pushed onto cg->ambient_roots so a nested
 * call can find it), or NULL for a synthesized, non-source slot (e.g.
 * gen_slice's implicit end) -- never pending-tracked by liveness.c,
 * so never looked up either way. `slang_type` is this value's own
 * slang type (as sequenced, i.e. after any cast the caller already
 * applied) -- registration/ambient-push only happens when it's
 * type_is_gc_ptr-true, matching exactly what liveness.c itself would
 * ever track or a nested call's root list would ever need: a scalar
 * (int/float/bool/...) sibling gets sequenced for evaluation-order
 * (Risk 1 applies to every type, not just GC pointers) but never
 * registered -- registering it anyway would silently cast a plain
 * integer to (void*) into some later sibling's root array, wrong
 * regardless of whether anything reads it yet (caught by -Wint-to-
 * void-pointer-cast on a struct literal with scalar+GC-pointer
 * fields mixed, e.g. demo/main.sl's RollResult). The caller must
 * snapshot cg->ambient_count before the first sibling and restore it
 * after the last, exactly like cg->expect's own save/restore (see
 * every call site). A no-op (returns `text` unchanged, *prelude*
 * untouched, no registration) when `seq_id < 0` -- the caller's
 * signal that there's only one sibling, with no one to be unsequenced
 * relative to. */
char *sequence_one(CG *cg, int seq_id, int idx, const char *ctype,
                   const char *slang_type, char *text, Expr *expr_node,
                   StrBuf *prelude) {
    if (seq_id < 0)
        return text;
    char *name = xasprintf("_sl_seq%d_%d", seq_id, idx);
    sb_append(prelude, xasprintf("%s %s = %s; ", ctype, name, text));
    if (expr_node && type_has_gc_roots(cg, slang_type)) {
        expr_tmp_register(cg, expr_node, name, slang_type);
        ambient_push_value_roots(cg, name, slang_type);
    }
    return name;
}

/* Keep every GC pointer a C value holds rooted while it sits in a temp:
 * the value itself when it is one, else each pointer inside it -- a value
 * struct's fields and a result's two sides, recursively. A value struct
 * nested in another used to be pushed as if it were a single pointer. */
void ambient_push_guarded_value_roots(CG *cg, const char *guard,
                                        const char *expr, const char *t) {
    if (type_is_gc_ptr(cg, t)) {
        if (guard)
            ambient_root_push(cg, xasprintf("((%s) ? (void *)(%s) : NULL)",
                                            guard, expr));
        else
            ambient_root_push(cg, expr);
        return;
    }
    char *inner = NULL;
    if (type_wrap(t, &inner) == TW_OWN) {
        StructDef *sd = struct_find_canon(cg, inner);
        if (sd && !sd->is_gc && struct_has_gc_fields(cg, sd)) {
            char *g2 = guard ? xasprintf("(%s) && (%s)", guard, expr)
                             : xasprintf("(%s)", expr);
            for (int j = 0; j < sd->nfields; j++) {
                if (type_has_gc_roots(cg, sd->ftypes[j]))
                    ambient_push_guarded_value_roots(
                        cg, g2,
                        xasprintf("%s->%s", expr,
                                  sanitize_ident(sd->fields[j])),
                        sd->ftypes[j]);
            }
        }
        return;
    }
    if (is_result(t)) {
        char *tv, *te;
        result_te(t, &tv, &te);
        ambient_push_guarded_value_roots(cg, guard, xasprintf("%s.v", expr), tv);
        ambient_push_guarded_value_roots(cg, guard, xasprintf("%s.e", expr), te);
        return;
    }
    if (is_opt(t)) {
        ambient_push_guarded_value_roots(cg, guard, xasprintf("%s.v", expr),
                                         opt_inner(t));
        return;
    }
    if (is_tagged_enum(cg, t)) {
        EnumDef *ed = enum_find_canon(cg, t);
        for (int v = 0; v < ed->nvariants; v++) {
            for (int f = 0; f < ed->v_ntypes[v]; f++) {
                const char *ft = ed->v_types[v][f];
                if (!type_has_gc_roots(cg, ft))
                    continue;
                char *vg = guard
                               ? xasprintf("(%s) && ((%s).tag == %d)", guard,
                                           expr, (int)ed->values[v])
                               : xasprintf("((%s).tag == %d)", expr,
                                           (int)ed->values[v]);
                char *fe = xasprintf("((%s).u.v%d._%d)", expr, v, f);
                ambient_push_guarded_value_roots(cg, vg, fe, ft);
            }
        }
        return;
    }
    StructDef *sd = struct_find_canon(cg, t);
    if (!sd || sd->is_gc)
        return;
    for (int j = 0; j < sd->nfields; j++)
        if (type_has_gc_roots(cg, sd->ftypes[j]))
            ambient_push_guarded_value_roots(
                cg, guard,
                xasprintf("%s.%s", expr, sanitize_ident(sd->fields[j])),
                sd->ftypes[j]);
}

void ambient_push_value_roots(CG *cg, const char *expr, const char *t) {
    ambient_push_guarded_value_roots(cg, NULL, expr, t);
}

void ambient_root_push(CG *cg, const char *name) {
    if (cg->ambient_count == cg->ambient_cap) {
        cg->ambient_cap = cg->ambient_cap ? cg->ambient_cap * 2 : 8;
        cg->ambient_roots = (char **)xrealloc(
            cg->ambient_roots, cg->ambient_cap * sizeof(char *));
    }
    cg->ambient_roots[cg->ambient_count++] = (char *)name;
}
/* The FuncSig a plain or package-qualified call names, when it is a
 * slang function (not a method, native or extern), else NULL. */
/* The declared method `recv.m(..)` calls for a receiver of type
 * recv_t: a method of a struct (value or gc), never one of a generic
 * instance (instantiated lazily, after leaf analysis) and never a
 * fn-typed field of the same name, which wins over a method in codegen. */
FuncSig *method_of_call_type(CG *cg, const char *recv_t, const char *mname) {
    if (!recv_t)
        return NULL;
    if (!strncmp(recv_t, "&mut ", 5))
        recv_t += 5;
    else if (recv_t[0] == '&')
        recv_t += 1;
    StructDef *sd = struct_of_type(cg, recv_t);
    if (!sd || sd->inst)
        return NULL;
    for (int i = 0; i < sd->nfields; i++)
        if (!strcmp(sd->fields[i], mname) && is_fn(sd->ftypes[i]))
            return NULL;
    FuncSig *fs = method_find(cg, sd, mname, 0);
    return (fs && !fs->is_extern) ? fs : NULL;
}

FuncSig *user_fn_of_call(CG *cg, Expr *e) {
    const char *name = e->as.call.name;
    char *left, *right;
    if (split_dotted(name, &left, &right)) {
        const char *pkg = import_try(cg, left);
        if (!pkg) {
            /* recv.m(..) on a local: the method its declared type has */
            VarSym *v = var_find(cg, left);
            return v && v->slang ? method_of_call_type(cg, v->slang, right)
                                 : NULL;
        }
        if (is_native_pkg(cg, pkg))
            return NULL;
        FuncSig *fs = sig_find_in(cg, pkg, right);
        return (fs && fs->is_pub && !fs->method_of && !fs->is_extern) ? fs : NULL;
    }
    if (var_find(cg, name))
        return NULL; /* a local function value, not the declared fn */
    FuncSig *fs = sig_find_in(cg, cg->cur_pkg, name);
    return (fs && !fs->method_of && !fs->is_extern) ? fs : NULL;
}

static int expr_can_alloc_or_park(CG *cg, Expr *e);

/* f(args) where f is a leaf slang function (compute_leaf_fns) and no
 * argument can allocate or park: no collection point. */
int user_leaf_call(CG *cg, Expr *e) {
    if (!e || e->kind != EX_CALL)
        return 0;
    FuncSig *fs = user_fn_of_call(cg, e);
    if (!fs || !fs->leaf)
        return 0;
    for (int i = 0; i < e->as.call.nargs; i++)
        if (expr_can_alloc_or_park(cg, e->as.call.args[i]))
            return 0;
    return 1;
}

/* pkg.f(args) where pkg is a native package, f is a leaf
 * (native_is_leaf), and no argument can allocate or park. */
static int expr_can_alloc_or_park(CG *cg, Expr *e);
int native_leaf_call(CG *cg, Expr *e) {
    if (!e || e->kind != EX_CALL)
        return 0;
    char *left, *right;
    if (!split_dotted(e->as.call.name, &left, &right))
        return 0;
    const char *pkg = import_try(cg, left);
    if (!pkg || !is_native_pkg(cg, pkg) || !native_is_leaf(pkg, right))
        return 0;
    for (int i = 0; i < e->as.call.nargs; i++)
        if (expr_can_alloc_or_park(cg, e->as.call.args[i]))
            return 0;
    return 1;
}

static int expr_can_alloc_or_park(CG *cg, Expr *e) {
    if (!e)
        return 0;
    switch (e->kind) {
    case EX_INT:
    case EX_FLOAT:
    case EX_BOOL:
    case EX_STRING:
        return 0;
    case EX_IDENT:
        return !strcmp(e->as.ident.name, "none");
    case EX_BYTES:
    case EX_LIST:
    case EX_MAPLIT:
    case EX_STRUCTLIT:
        return 1;
    case EX_CAST:
        return expr_can_alloc_or_park(cg, e->as.cast.operand);
    case EX_UNARY:
        return expr_can_alloc_or_park(cg, e->as.unary.operand);
    case EX_BINARY:
        return expr_can_alloc_or_park(cg, e->as.binary.lhs) ||
               expr_can_alloc_or_park(cg, e->as.binary.rhs);
    case EX_INDEX:
        return expr_can_alloc_or_park(cg, e->as.index.base) ||
               expr_can_alloc_or_park(cg, e->as.index.index);
    case EX_SLICE:
        return expr_can_alloc_or_park(cg, e->as.slice.base) ||
               expr_can_alloc_or_park(cg, e->as.slice.start) ||
               expr_can_alloc_or_park(cg, e->as.slice.end);
    case EX_FIELD:
        return expr_can_alloc_or_park(cg, e->as.field.base);
    case EX_SPAWN:
        return 1;
    case EX_SWITCH:
        /* An arm value may allocate or park; the arms carry their
         * own safepoint brackets, so the switch itself needs none --
         * but callers asking "can this park" get the conservative
         * answer. */
        return 1;
    case EX_METHOD:
        /* a user method: like the dotted-call case below, it may allocate
         * or park, whatever its receiver and arguments are */
        return 1;
    case EX_CALL: {
        const char *name = e->as.call.name;
        if (!strcmp(name, "len") || !strcmp(name, "until_never") ||
            !strcmp(name, "until_hit") || !strcmp(name, "fault_kind") ||
            !strcmp(name, "fault_code") || !strcmp(name, "fault_op") ||
            !strcmp(name, "peer_port") || !strcmp(name, "bytes_ptr") ||
            !strcmp(name, "wire_put") || !strcmp(name, "wire_put_bytes"))
            return 0;
        for (int i = 0; i < e->as.call.nargs; i++) {
            if (expr_can_alloc_or_park(cg, e->as.call.args[i]))
                return 1;
        }
        {
            FuncSig *ufs = user_fn_of_call(cg, e);
            if (ufs && ufs->leaf)
                return 0;
        }
        char *left, *right;
        if (split_dotted(name, &left, &right)) {
            const char *pkg = import_try(cg, left);
            if (pkg && is_native_pkg(cg, pkg))
                return !native_is_leaf(pkg, right);
            const char *recv_t = NULL;
            if (!pkg)
                recv_t = infer_ident_name(cg, left, e->line);
            if (recv_t && type_is_arena(recv_t)) {
                if (!strcmp(right, "reset") || !strcmp(right, "left"))
                    return 0;
                return 1;
            }
            if (recv_t && type_is_trip(recv_t)) {
                if (!strcmp(right, "down"))
                    return 0;
                return 1;
            }
            if (recv_t && type_is_link(recv_t)) {
                if (!strcmp(right, "peer") || !strcmp(right, "port"))
                    return 0;
                return 1;
            }
            return 1;
        }
        return 1;
    }
    }
    return 1;
}

int safepoint_elidable(CG *cg, Expr *e) {
    if (!e || e->kind != EX_CALL)
        return 0;
    /* A leaf native over arguments that cannot collect is no collection
     * point, so nothing -- live, pending or ambient -- needs rooting at
     * it (its own arguments are registered as ambient roots, which the
     * check below would otherwise take for a reason to keep the
     * bracket). */
    if (native_leaf_call(cg, e) || user_leaf_call(cg, e))
        return 1;
    if (cg->ambient_count != 0)
        return 0;
    if (!expr_can_alloc_or_park(cg, e))
        return 1;
    if (live_set_nnamed(e->live_set) != 0 || live_set_npending(e->live_set) != 0)
        return 0;
    const char *name = e->as.call.name;
    if (!strcmp(name, "len") || !strcmp(name, "until_never") ||
        !strcmp(name, "until_hit") || !strcmp(name, "fault_kind") ||
        !strcmp(name, "fault_code") || !strcmp(name, "fault_op") ||
        !strcmp(name, "peer_port") || !strcmp(name, "bytes_ptr") ||
        !strcmp(name, "wire_put") || !strcmp(name, "wire_put_bytes"))
        return 1;
    char *left, *right;
    if (split_dotted(name, &left, &right)) {
        const char *pkg = import_try(cg, left);
        if (pkg && is_native_pkg(cg, pkg))
            return 0;
        const char *recv_t = NULL;
        if (!pkg)
            recv_t = infer_ident_name(cg, left, e->line);
        if (recv_t && type_is_arena(recv_t) &&
            (!strcmp(right, "reset") || !strcmp(right, "left")))
            return 1;
        if (recv_t && type_is_trip(recv_t) && !strcmp(right, "down"))
            return 1;
        if (recv_t && type_is_link(recv_t) &&
            (!strcmp(right, "peer") || !strcmp(right, "port")))
            return 1;
    }
    return 0;
}


/* Tier 10: wraps `inner` (already-generated C expression text for
 * node `e`, of C type `result_ctype`, or NULL if void) with a
 * safepoint bracket built from e->live_set (named + pending) plus
 * whatever's currently on cg->ambient_roots -- generalizes the
 * bracket gen_call originally built inline for its own user/method
 * calls, so every EX_CALL-shaped codegen path (gen_call itself,
 * gen_ctor, gen_builtin_call, native_gen, json_call_gen, and the
 * `none` literal, which liveness.c treats as a 4th safepoint kind
 * alongside CALL/LIST/MAPLIT/STRUCTLIT) shares one implementation
 * instead of duplicating it. `prelude` is optional priming C
 * statements (e.g. a caller's own argument-sequencing temps) to
 * splice in ahead of the bracket -- pass NULL or "" when there are
 * none. Caller is responsible for having already popped its own
 * ambient contributions (if it pushed any while sequencing its own
 * arguments) before calling this -- cg->ambient_count is read as-is,
 * exactly like gen_call's own tail used to read its local
 * ambient_mark once already restored to that value. sl_rt_safepoint_top
 * is what the mark-sweep collector (runtime_gc.c) walks for roots, so
 * every root this bracket protects is real, load-bearing GC state, not
 * inert bookkeeping. Returns `inner` unchanged (or, with a prelude but
 * nothing to protect, just the prelude spliced ahead of it) if there's
 * nothing to protect. */
char *wrap_safepoint(CG *cg, Expr *e, const char *result_ctype,
                     const char *prelude, char *inner) {
    int has_prelude = prelude && prelude[0] != '\0';
    /* Inside a leaf function no bracket at all: its callers hold their
     * live values unrooted across the call (user_leaf_call), so a
     * collection here could free them. compute_leaf_fns admits only
     * calls that neither allocate-and-collect nor park, and allocation
     * never collects by itself, so the bracket was protecting nothing
     * this body can trigger -- e.g. len() among a native's arguments,
     * which ambient roots alone used to keep bracketed. */
    if (cg->in_leaf_fn || safepoint_elidable(cg, e)) {
        if (!has_prelude)
            return inner;
        return xasprintf("({ %s%s; })", prelude, inner);
    }
    int nlive_named = cg->in_defer_cleanup ? 0 : live_set_nnamed(e->live_set);
    int nlive_pending = cg->in_defer_cleanup ? 0 : live_set_npending(e->live_set);
    int nambient = cg->ambient_count;
    int nroots = nambient;
    for (int i = 0; i < nlive_named; i++)
        nroots += count_named_gc_roots(cg, live_set_named(e->live_set, i));
    for (int i = 0; i < nlive_pending; i++)
        nroots += count_gc_root_exprs(
            cg, pending_type(cg, live_set_pending(e->live_set, i)));
    if (codegen_get_mem_mode() == SL_MEM_MODE_TRITIER || nroots == 0) {
        if (!has_prelude)
            return inner;
        return xasprintf("({ %s%s; })", prelude, inner);
    }

    int sp_id = cg->tmp_id++;
    StrBuf sp;
    sb_init(&sp);
    sb_append(&sp, xasprintf("void *_sl_sp%d_roots[] = { ", sp_id));
    int wrote = 0;
    for (int i = 0; i < nlive_named; i++)
        append_named_gc_roots(cg, &sp, live_set_named(e->live_set, i),
                              &wrote);
    for (int i = 0; i < nlive_pending; i++) {
        Expr *p = live_set_pending(e->live_set, i);
        const char *tn = expr_tmp_find(cg, p);
        if (!tn)
            cg_error(e->line,
                     "internal error: liveness-pending value has no "
                     "registered temp at line %d",
                     p->line);
        const char *pt = pending_type(cg, p);
        if (type_is_gc_ptr(cg, pt)) {
            if (wrote++)
                sb_append(&sp, ", ");
            sb_append(&sp, xasprintf("(void *)%s", tn));
        } else {
            append_gc_root_expr(cg, &sp, tn, pt, &wrote);
        }
    }
    for (int i = 0; i < nambient; i++) {
        if (wrote++)
            sb_append(&sp, ", ");
        sb_append(&sp, xasprintf("(void *)%s", cg->ambient_roots[i]));
    }
    sb_append(&sp, "}; ");
    sb_append(&sp, xasprintf("sl_safepoint _sl_sp%d; "
                             "sl_rt_safepoint_enter_s(SL_SELF(), &_sl_sp%d, _sl_sp%d_roots, %d); ",
                             sp_id, sp_id, sp_id, nroots));

    StrBuf block;
    sb_init(&block);
    sb_append(&block, "({ ");
    if (has_prelude)
        sb_append(&block, prelude);
    sb_append(&block, sp.data);
    free(sp.data);
    if (result_ctype) {
        sb_append(&block,
                  xasprintf("%s _sl_spres%d = %s; sl_rt_safepoint_exit_s(SL_SELF()); "
                            "_sl_spres%d; })",
                            result_ctype, sp_id, inner, sp_id));
    } else {
        sb_append(&block,
                  xasprintf("%s; sl_rt_safepoint_exit_s(SL_SELF()); })", inner));
    }
    return block.data;
}

/* A package-level function (or extern) by name. Never a method: those
 * live in their struct's namespace -- see method_find. */
/* An instance of a generic function is excluded from sig_map: it shares its
 * (pkg, name) with every OTHER instance of the same function, so a bare name
 * search cannot tell them apart -- only the call site's argument types can,
 * which is what generic_call_sig unifies against. A caller that reaches here
 * for a call that might be generic must fall back to generic_call_sig itself
 * when this returns NULL. */
FuncSig *sig_find_in(CG *cg, const char *pkg, const char *name) {
    if (cg->decls_done && !cg->sig_map_full) {
        char pkbuf[192];
        for (int i = 0; i < cg->sigs.count; i++) {
            FuncSig *s = cg->sigs.items[i];
            if (s->inst_key || s->method_of)
                continue;
            char *pkey = sv_pair_key(pkbuf, sizeof pkbuf, s->pkg, s->name);
            if (!sv_get(&cg->sig_map, pkey))
                sv_put(&cg->sig_map, pkey, s);
            if (pkey != pkbuf)
                free(pkey);
        }
        cg->sig_map_full = 1;
    }
    char kbuf[192];
    char *key = sv_pair_key(kbuf, sizeof kbuf, pkg, name);
    void *hit = sv_get(&cg->sig_map, key);
    if (cg->sig_map_full) {
        if (key != kbuf)
            free(key);
        return (!hit || hit == SV_NO) ? NULL : (FuncSig *)hit;
    }
    if (hit) {
        if (key != kbuf)
            free(key);
        return hit == SV_NO ? NULL : (FuncSig *)hit;
    }
    FuncSig *found = NULL;
    for (int i = 0; i < cg->sigs.count && !found; i++) {
        if (cg->sigs.items[i]->inst_key)
            continue;
        if (!cg->sigs.items[i]->method_of &&
            !strcmp(cg->sigs.items[i]->pkg, pkg) &&
            !strcmp(cg->sigs.items[i]->name, name))
            found = cg->sigs.items[i];
    }
    sv_put(&cg->sig_map, key, found ? (void *)found : SV_NO);
    if (key != kbuf)
        free(key);
    return found;
}

void glob_push(CG *cg, const char *name, const char *pkg,
                      const char *slang, int is_pub) {
    if (cg->globs.count == cg->globs.cap) {
        cg->globs.cap = cg->globs.cap ? cg->globs.cap * 2 : 16;
        cg->globs.items = (GlobSym *)xrealloc(
            cg->globs.items, cg->globs.cap * sizeof(GlobSym));
    }
    cg->globs.items[cg->globs.count].name = (char *)name;
    cg->globs.items[cg->globs.count].pkg = (char *)pkg;
    cg->globs.items[cg->globs.count].slang = slang;
    cg->globs.items[cg->globs.count].is_pub = is_pub;
    cg->globs.count++;
    cg_cache_clear_one(&cg->glob_map);
}

GlobSym *glob_find(CG *cg, const char *pkg, const char *name) {
    char kbuf[192];
    char *key = sv_pair_key(kbuf, sizeof kbuf, pkg, name);
    void *hit = sv_get(&cg->glob_map, key);
    if (hit) {
        if (key != kbuf)
            free(key);
        return hit == SV_NO ? NULL
                            : &cg->globs.items[(size_t)((uintptr_t)hit - 2)];
    }
    int found = -1;
    for (int i = 0; i < cg->globs.count && found < 0; i++) {
        if (!strcmp(cg->globs.items[i].pkg, pkg) &&
            !strcmp(cg->globs.items[i].name, name))
            found = i;
    }
    sv_put(&cg->glob_map, key,
           found >= 0 ? (void *)(uintptr_t)(found + 2) : SV_NO);
    if (key != kbuf)
        free(key);
    return found >= 0 ? &cg->globs.items[found] : NULL;
}

void import_push(CG *cg, const char *owner, const char *alias,
                        const char *target) {
    if (cg->imports.count == cg->imports.cap) {
        cg->imports.cap = cg->imports.cap ? cg->imports.cap * 2 : 16;
        cg->imports.items = (ImportBind *)xrealloc(
            cg->imports.items, cg->imports.cap * sizeof(ImportBind));
    }
    cg->imports.items[cg->imports.count].owner = (char *)owner;
    cg->imports.items[cg->imports.count].alias = (char *)alias;
    cg->imports.items[cg->imports.count].target = (char *)target;
    cg->imports.count++;
    cg_cache_clear_one(&cg->import_map);
}

const char *import_try(CG *cg, const char *alias) {
    char kbuf[192];
    char *key = sv_pair_key(kbuf, sizeof kbuf, cg->cur_pkg, alias);
    void *hit = sv_get(&cg->import_map, key);
    if (hit) {
        if (key != kbuf)
            free(key);
        return hit == SV_NO ? NULL : (const char *)hit;
    }
    const char *found = NULL;
    for (int i = 0; i < cg->imports.count && !found; i++) {
        ImportBind *b = &cg->imports.items[i];
        if (!strcmp(b->owner, cg->cur_pkg) && !strcmp(b->alias, alias))
            found = b->target;
    }
    sv_put(&cg->import_map, key, found ? (void *)(uintptr_t)found : SV_NO);
    if (key != kbuf)
        free(key);
    return found;
}

const char *import_target(CG *cg, const char *alias, int line) {
    const char *t = import_try(cg, alias);
    if (!t)
        cg_error(line, "'%s' is not an imported package", alias);
    return t;
}

/* Names of compiler-provided packages (see loader.c NATIVE_PKGS). */
int is_native_pkg(CG *cg, const char *name) {
    for (int i = 0; i < cg->nnat; i++) {
        if (!strcmp(cg->nat_pkgs[i], name))
            return 1;
    }
    return 0;
}

/* Whether the native package `name` is actually imported somewhere in
 * this program -- the "should its runtime/forced types/etc. be
 * emitted at all" check every native package's conditional-inclusion
 * logic shares (see e.g. emit_native_runtime, force_native_result_types). */
int want_pkg(CG *cg, const char *name) {
    for (int i = 0; i < cg->imports.count; i++) {
        if (!strcmp(cg->imports.items[i].target, name) &&
            is_native_pkg(cg, name))
            return 1;
    }
    return 0;
}

/* Activate cg->expect while inferring/generating an expression whose
 * type is known from context (annotated lets, returns, assignments,
 * call arguments). Returns the previous expectation so the caller can
 * restore it. */
const char *expect_push(CG *cg, const char *t) {
    const char *saved = cg->expect;
    /* Narrow on purpose: a builtin like len()/push() infers its OWN
     * argument without clearing expect around it first (nothing needed
     * to, historically -- expect only mattered to none/some/ok/err/[]
     * literals, which len()'s argument can never structurally be), so
     * whatever expect already holds leaks straight through a call
     * nested inside one. Widening this filter to plain scalar/struct
     * types made that leak observable: a generic function's OWN
     * return-only unification, several calls further in, picked up an
     * unrelated outer expectation and bound its type parameter to the
     * wrong thing. Kept to opt/result/chan/join/arr, a generic
     * function's return-only type parameter is inferrable exactly when
     * none/[] can already infer theirs from the same expected type --
     * which is the mechanism the generics plan named. A scalar/struct
     * return-only parameter is refused with a clear message instead of
     * risking that leak. A map is a container like an array: its
     * literal's keys and values read their types from it
     * ({"a": none} against map[str]opt[int]).
     *
     * A fn type is let through too: it is how a generic function named
     * as a value learns its type arguments (generic_value_sig). Leaking
     * it into a nested generic call can only bind a return-only type
     * parameter to that fn type, whose result then fails the outer
     * site's own assignability check -- an error, never a wrong binding
     * that compiles. */
    if (t && (is_opt(t) || is_result(t) || is_chan(t) || is_join(t) ||
              is_arr(t) || is_map(t) || is_fn(t)))
        cg->expect = t;
    return saved;
}

int split_dotted(const char *name, char **left, char **right) {
    const char *dot = strchr(name, '.');
    if (!dot)
        return 0;
    size_t l = (size_t)(dot - name);
    char *a = (char *)xmalloc(l + 1);
    memcpy(a, name, l);
    a[l] = '\0';
    *left = a;
    *right = xstrdup(dot + 1);
    return 1;
}

char *sanitize_pkg(const char *name) {
    char *s = xstrdup(name);
    for (char *p = s; *p; p++) {
        if (!(isalnum((unsigned char)*p) || *p == '_'))
            *p = '_';
    }
    if (isdigit((unsigned char)s[0])) {
        char *t = xasprintf("p_%s", s);
        return t;
    }
    return s;
}

char *mangle_func(const char *pkg, const char *name) {
    return xasprintf("sl_%s_%s", sanitize_pkg(pkg), sanitize_ident(name));
}

/* The C symbol for a signature. A method's includes its struct, so
 * `impl Client { fn get }` and a package-level `fn get` -- or two structs'
 * `get` methods -- are different functions in C as they are in slang.
 * collect_decls checks the whole set for collisions. */
static unsigned long long fnv64(const char *s) {
    unsigned long long h = 1469598103934665603ULL;
    for (; *s; s++) {
        h ^= (unsigned char)*s;
        h *= 1099511628211ULL;
    }
    return h;
}

char *mangle_sig(FuncSig *sig) {
    if (sig->is_extern)
        return xasprintf("sl_x_%s", sig->name);
    if (sig->method_of) {
        /* An instance's canonical name carries its arguments and their
         * dots (`main.Box[main.Point]`), which neither the last-dot split
         * below nor C itself can spell -- take the struct's own C name,
         * hash and all, so two instances' methods never collide. */
        if (strchr(sig->method_of, '['))
            return xasprintf("%s__m_%s", mangle_struct(sig->method_of),
                             sanitize_ident(sig->name));
        const char *dot = strrchr(sig->method_of, '.');
        const char *sname = dot ? dot + 1 : sig->method_of;
        return xasprintf("sl_%s_%s__m_%s", sanitize_pkg(sig->pkg),
                         sanitize_ident(sname), sanitize_ident(sig->name));
    }
    if (sig->inst_key)
        return xasprintf("%s__g%016llx", mangle_func(sig->pkg, sig->name),
                         fnv64(sig->inst_key));
    return mangle_func(sig->pkg, sig->name);
}

FuncSig *sig_of_decl(CG *cg, FuncDecl *f) {
    if (f->sig_idx <= 0 || f->sig_idx > cg->sigs.count)
        return NULL;
    return cg->sigs.items[f->sig_idx - 1];
}

char *mangle_glob(const char *pkg, const char *name) {
    return xasprintf("sl_g_%s_%s", sanitize_pkg(pkg), sanitize_ident(name));
}

char *path_base(const char *path) {
    const char *slash = strrchr(path, '/');
    return xstrdup(slash ? slash + 1 : path);
}

StructDef *struct_find_canon(CG *cg, const char *canon) {
    void *hit = sv_get(&cg->struct_map, canon);
    if (hit)
        return hit == SV_NO ? NULL : (StructDef *)hit;
    StructDef *found = NULL;
    for (int i = 0; i < cg->structs.count && !found; i++) {
        if (!strcmp(cg->structs.items[i]->canonical, canon))
            found = cg->structs.items[i];
    }
    sv_put(&cg->struct_map, canon, found ? (void *)found : SV_NO);
    return found;
}

StructDef *struct_find_in_pkg(CG *cg, const char *pkg,
                                     const char *name) {
    char kbuf[192];
    char *key = sv_pair_key(kbuf, sizeof kbuf, pkg, name);
    void *hit = sv_get(&cg->struct_pkg_map, key);
    if (hit) {
        if (key != kbuf)
            free(key);
        return hit == SV_NO ? NULL : (StructDef *)hit;
    }
    StructDef *found = NULL;
    for (int i = 0; i < cg->structs.count && !found; i++) {
        if (!strcmp(cg->structs.items[i]->pkg, pkg) &&
            !strcmp(cg->structs.items[i]->name, name))
            found = cg->structs.items[i];
    }
    sv_put(&cg->struct_pkg_map, key, found ? (void *)found : SV_NO);
    if (key != kbuf)
        free(key);
    return found;
}

/* 64-bit FNV-1a. Only ever names a generic instance's C symbol. */

char *mangle_struct(const char *canon) {
    char *l, *r;
    split_dotted(canon, &l, &r);
    /* A generic instance's canonical name carries its arguments, which C
     * cannot spell: `main.Box[main.Point]`. Keep the readable part and add
     * a hash of the whole, so two instances never collide and a
     * non-generic struct's name is exactly what it always was. */
    char *br = strchr(r, '[');
    if (br) {
        *br = '\0';
        return xasprintf("sl_st_%s_%s__g%016llx", sanitize_pkg(l),
                         sanitize_ident(r), fnv64(canon));
    }
    return xasprintf("sl_st_%s_%s", sanitize_pkg(l), sanitize_ident(r));
}

/* C type for a slang type, including maps, user-defined structs, and
 * monomorphized opt/result instantiations. */
const char *ctype_defer_slot(CG *cg, const char *t) {
    char *inner;
    if (t && type_wrap(t, &inner) == TW_REFMUT) {
        const char *ic = ctype_of(cg, inner);
        return ic ? xasprintf("%s *", ic) : NULL;
    }
    return ctype_of(cg, t);
}

static const char *ctype_of_uncached(CG *cg, const char *t) {
    char *inner;
    TypeWrap w = type_wrap(t, &inner);
    if (w != TW_NONE) {
        const char *ic = ctype_of(cg, inner);
        if (!ic)
            return NULL;
        if (w == TW_REF) {
            size_t len = strlen(ic);
            if ((len > 0 && ic[len - 1] == '*') ||
                (len >= 9 && !strcmp(ic + len - 9, "*restrict")))
                return xasprintf("%s const *", ic);
            return xasprintf("const %s *", ic);
        }
        if (w == TW_REFMUT)
            return xasprintf("%s *restrict", ic);
        return xasprintf("%s *", ic);
    }
    const char *m = map_type(t);
    if (m)
        return m;
    if (is_enum(cg, t))
        return is_tagged_enum(cg, t) ? mangle_enum(t) : "int32_t";
    if (is_map(t))
        return "sl_map *";
    if (is_chan(t))
        return "sl_chan *";
    if (is_join(t))
        return "sl_join *";
    if (is_fn(t))
        return fn_cname(cg, t);
    if (is_opt(t))
        return opt_cname(cg, opt_inner(t));
    if (is_result(t)) {
        char *tv, *tev;
        result_te(t, &tv, &tev);
        const char *cn = res_cname(cg, tv, tev);
        if (!type_is_gc_ptr(cg, t))
            return cn;
        return xasprintf("%s *", cn);
    }
    if (struct_find_canon(cg, t)) {
        const char *mn = mangle_struct(t);
        if (struct_type_is_gc(cg, t))
            return xasprintf("%s *", mn);
        return mn;
    }
    return NULL;
}

const char *ctype_of(CG *cg, const char *t) {
    if (cg->decls_done && t) {
        void *hit = sv_get(&cg->ctype_map, t);
        if (hit)
            return cg->ctype_vals[(size_t)((uintptr_t)hit - 1)];
    }
    const char *res = ctype_of_uncached(cg, t);
    if (cg->decls_done && t && res) {
        if (cg->nctype_vals == cg->ctype_vals_cap) {
            cg->ctype_vals_cap =
                cg->ctype_vals_cap ? cg->ctype_vals_cap * 2 : 64;
            cg->ctype_vals = (const char **)xrealloc(
                cg->ctype_vals,
                (size_t)cg->ctype_vals_cap * sizeof(const char *));
        }
        int idx = cg->nctype_vals++;
        cg->ctype_vals[idx] = res;
        sv_put(&cg->ctype_map, t, (void *)(uintptr_t)(idx + 1));
    }
    return res;
}

/* Resolve a type name as written to its canonical form: builtin types
 * pass through; struct names gain their package qualifier ("Point" ->
 * "main.Point"); containers canonicalize recursively. */
const char *canon_type(CG *cg, const char *t, int line) {
    const char *bound;
    /* a type parameter of the generic instance being built: its argument
     * is already canonical, so it is the answer as it stands */
    if (cg->tenv && tenv_lookup(cg, t, &bound))
        return bound;
    char *winner;
    TypeWrap w = type_wrap(t, &winner);
    if (w != TW_NONE) {
        const char *ci = canon_type(cg, winner, line);
        char *lt = type_lifetime(t);
        if ((w == TW_OWN || w == TW_GC) && !type_is_boxable(cg, ci))
            cg_error(line,
                     "'%s' can only wrap a value type (got '%s')",
                     w == TW_OWN ? "own" : "gc", ci);
        if (lt && w == TW_REF)
            return xasprintf("&'%s %s", lt, ci);
        if (lt && w == TW_REFMUT)
            return xasprintf("&'%s mut %s", lt, ci);
        return wrap_prefix(w, ci);
    }
    /* containers first: their inner types must be canonicalized
     * recursively (map_type() would otherwise match the whole
     * container and skip that step) */
    if (t[0] == '[') {
        size_t n = strlen(t);
        char *inner = (char *)xmalloc(n - 1);
        memcpy(inner, t + 1, n - 2);
        inner[n - 2] = '\0';
        const char *ci = canon_type(cg, inner, line);
        return xasprintf("[%s]", ci);
    }
    if (is_map(t)) {
        char *k, *v;
        map_kv(t, &k, &v);
        /* canonicalize the key too (not just the value) so a bare or
         * dotted enum type name resolves the same way any other type
         * reference does, before the is_map_key check. is_map_key's own
         * built-ins (int/str/bool) are unaffected: map_type() already
         * returns them unchanged from canon_type. */
        const char *ck = canon_type(cg, k, line);
        if (!is_map_key(cg, ck))
            cg_error(line,
                     "map keys must be an integer type, str, bool, or "
                     "enum (got '%s')",
                     ck);
        const char *cv = canon_type(cg, v, line);
        return xasprintf("map[%s]%s", ck, cv);
    }
    if (is_opt(t)) {
        char *inner = opt_inner(t);
        const char *ci = canon_type(cg, inner, line);
        opt_cname(cg, ci); /* register the instantiation */
        return xasprintf("opt[%s]", ci);
    }
    if (is_result(t)) {
        char *a, *b;
        result_te(t, &a, &b);
        const char *ca = canon_type(cg, a, line);
        const char *cb = canon_type(cg, b, line);
        res_cname(cg, ca, cb); /* register the instantiation */
        return xasprintf("result[%s,%s]", ca, cb);
    }
    if (is_chan(t)) {
        const char *ci = canon_type(cg, chan_elem(t), line);
        return xasprintf("chan[%s]", ci);
    }
    if (is_join(t)) {
        const char *ci = canon_type(cg, join_elem(t), line);
        return xasprintf("join[%s]", ci);
    }
    if (is_fn(t)) {
        /* Canonicalise the parts, so fn(Point) and fn(geom.Point)
           resolve to one type rather than two that never compare
           equal. */
        char **ps, *r;
        int np = fn_parts(t, &ps, &r);
        StrBuf b;
        if (np < 0)
            cg_error(line, "malformed function type '%s'", t);
        sb_init(&b);
        sb_append(&b, "fn(");
        for (int i = 0; i < np; i++) {
            if (i)
                sb_append(&b, ",");
            sb_append(&b, canon_type(cg, ps[i], line));
        }
        sb_append(&b, ")");
        if (r) {
            sb_append(&b, "->");
            sb_append(&b, canon_type(cg, r, line));
        }
        fn_cname(cg, b.data); /* register the instantiation */
        return b.data;
    }
    if (map_type(t))
        return t;
    {
        const char *g = generic_canon(cg, t, line);
        if (g)
            return g;
    }
    if (!strchr(t, '.')) {
        StructDef *sd = struct_find_in_pkg(cg, cg->cur_pkg, t);
        if (sd)
            return sd->canonical;
        EnumDef *ed = enum_find_in_pkg(cg, cg->cur_pkg, t);
        if (!ed) {
            generic_needs_args(cg, cg->cur_pkg, t, line);
            cg_error(line, "unknown type '%s'", t);
        }
        return ed->canonical;
    }
    char *l, *r;
    split_dotted(t, &l, &r);
    const char *pkg = import_try(cg, l);
    if (!pkg) {
        /* `l` is not an import alias of the CURRENT package -- but `t`
         * may not be text the programmer wrote at all. Generic-function
         * unification canonicalizes an ARGUMENT'S OWN inferred type,
         * which is already canonical and carries its real package name,
         * not necessarily one cur_pkg imports (a function in package
         * "lib" instantiated with an argument from package "main" never
         * imports "main"). Recognising it here, by its canonical name
         * already being on file, is what keeps canon_type idempotent;
         * genuinely unresolvable text still falls through to the error
         * below exactly as before. */
        StructDef *known = struct_find_canon(cg, t);
        if (known)
            return known->canonical;
        EnumDef *ked = enum_find_canon(cg, t);
        if (ked)
            return ked->canonical;
        cg_error(line, "'%s' is not an imported package", l);
    }
    StructDef *sd = struct_find_in_pkg(cg, pkg, r);
    if (sd) {
        if (!sd->is_pub)
            cg_error(line,
                     "type '%s' is not exported from package '%s' (add "
                     "'pub' to export it)",
                     r, pkg);
        return sd->canonical;
    }
    EnumDef *ed = enum_find_in_pkg(cg, pkg, r);
    if (!ed) {
        generic_needs_args(cg, pkg, r, line);
        cg_error(line, "package '%s' has no type '%s'", pkg, r);
    }
    if (!ed->is_pub)
        cg_error(line,
                 "type '%s' is not exported from package '%s' (add 'pub' "
                 "to export it)",
                 r, pkg);
    return ed->canonical;
}

/* ------------------------------------------------------------------ */
/* Output helpers                                                      */
/* ------------------------------------------------------------------ */

/* Formats into a stack buffer when the line fits, and into a heap one
 * sized by a first vsnprintf when it does not. A fixed 16 KB buffer used
 * to cut longer lines off silently -- a large list literal or a long
 * expression became C that did not compile, reported as raw cc errors. */
void emit_line(CG *cg, const char *fmt, ...) {
    if (cg->dry_skip_emit) {
        cg->dry_est_bytes += strlen(fmt) + 40;
        return;
    }
    static const char spaces[65] =
        "                                                                ";
    int nsp = cg->indent * 4;
    while (nsp > 0) {
        int chunk = nsp > 64 ? 64 : nsp;
        sb_append_n(cg->out, spaces, (size_t)chunk);
        nsp -= chunk;
    }
    if (!strchr(fmt, '%')) {
        sb_append_n(cg->out, fmt, strlen(fmt));
        sb_nl(cg->out);
        return;
    }
    char buf[16384];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    if (n < 0) {
        fprintf(stderr, "slang: internal error: cannot format generated code\n");
        exit(1);
    }
    if ((size_t)n < sizeof(buf)) {
        sb_append_n(cg->out, buf, (size_t)n);
    } else {
        char *big = (char *)xmalloc((size_t)n + 1);
        va_start(ap, fmt);
        vsnprintf(big, (size_t)n + 1, fmt, ap);
        va_end(ap);
        sb_append_n(cg->out, big, (size_t)n);
        free(big);
    }
    sb_nl(cg->out);
}

/* ------------------------------------------------------------------ */
/* Type inference                                                      */
/* ------------------------------------------------------------------ */

int is_builtin_name(const char *name) {
    for (int i = 0; i < N_BUILTINS; i++)
        if (!strcmp(name, BUILTIN_NAMES[i]))
            return 1;
    return 0;
}

/* Find a method `name` declared (via impl) for struct `sd`. `line` is
 * where it is being asked for: an instance's method is made on demand, and
 * an error inside its body reports that line as the request site. */
FuncSig *method_find(CG *cg, StructDef *sd, const char *name, int line) {
    /* Hits go through the cache; misses never do -- a miss may trigger
     * the instance creation below, which appends to the sig table, and
     * the reset that append carries must be what turns the next ask
     * into a hit the normal way. */
    char kbuf[256];
    size_t np = strlen(sd->pkg), no = strlen(sd->canonical),
           nn = strlen(name);
    char *key;
    if (np + no + nn + 3 <= sizeof kbuf) {
        memcpy(kbuf, sd->pkg, np);
        kbuf[np] = '\x01';
        memcpy(kbuf + np + 1, sd->canonical, no);
        kbuf[np + no + 1] = '\x01';
        memcpy(kbuf + np + no + 2, name, nn);
        kbuf[np + no + nn + 2] = '\0';
        key = kbuf;
    } else {
        key = xasprintf("%s\x01%s\x01%s", sd->pkg, sd->canonical, name);
    }
    void *hit = sv_get(&cg->method_map, key);
    if (hit)
        return (FuncSig *)hit;
    FuncSig *found = NULL;
    for (int i = 0; i < cg->sigs.count && !found; i++) {
        FuncSig *s = cg->sigs.items[i];
        if (!strcmp(s->pkg, sd->pkg) && !strcmp(s->name, name) &&
            s->method_of && !strcmp(s->method_of, sd->canonical))
            found = s;
    }
    if (found) {
        sv_put(&cg->method_map, key, found);
        if (key != kbuf)
            free(key);
        return found;
    }
    if (key != kbuf)
        free(key);
    /* An instance of a generic struct has no methods until one is asked
     * for. Every caller goes through here, so this is the only place that
     * has to know. */
    if (sd->inst)
        return method_instantiate(cg, sd, name, line ? line : sd->line);
    return NULL;
}

/* Resolve a possibly-dotted identifier to its slang type: locals,
 * package globals, imported package members, or struct field chains
 * ("rect.center.x"). */
// (implemented in infer.c as infer_ident_name)

/* ------------------------------------------------------------------ */
/* switch statements and expressions                                   */
/* ------------------------------------------------------------------ */

/* Classify a switch scrutinee type: 1 = integer family, 2 = bool,
// 3 = str, 4 = enum, 0 = anything else (not switchable). */
int switch_kind(CG *cg, const char *t) {
    if (is_int(t))
        return 1;
    if (!strcmp(t, "bool"))
        return 2;
    if (is_str(t))
        return 3;
    if (is_enum(cg, t))
        return 4;
    return 0;
}

/* Integer value of a case label: a plain int literal, a unary-minus
 * int, or an enum variant (rewritten to EX_INT with enum_ty by the
 * enum pass). big_u64 literals have no long long value (see
 * int_literal_value) and are rejected by the caller. */
static int switch_int_label_value(Expr *e, long long *out) {
    if (e->kind == EX_INT) {
        if (e->as.int_lit.big_u64)
            return 0;
        *out = e->as.int_lit.value;
        return 1;
    }
    return int_literal_value(e, out);
}

/* Raw u64 pattern of an int-literal label (the lexer's int_val holds
 * the bit pattern when big_u64 is set). Only meaningful for a u64
 * scrutinee; everything else goes through switch_int_label_value. */
static int switch_u64_label_value(Expr *e, unsigned long long *out) {
    if (e->kind == EX_INT) {
        *out = (unsigned long long)e->as.int_lit.value;
        return 1;
    }
    long long v;
    if (int_literal_value(e, &v) && v >= 0) {
        *out = (unsigned long long)v;
        return 1;
    }
    return 0;
}

/* Validate one arm's labels against the scrutinee kind. Returns 1 on
 * success; on failure reports the diagnostic and returns 0 (cg_error
 * never returns, so 0 is unreachable but keeps callers honest). */
static int switch_check_labels(int kind, const char *scrut_t,
                               EnumDef *ed, Expr **vals, int nvals,
                               long long *seen_ints, const char **seen_strs,
                               int *nseen) {
    for (int i = 0; i < nvals; i++) {
        Expr *lb = vals[i];
        if (kind == 1) {
            long long v;
            if (lb->kind == EX_INT && lb->as.int_lit.enum_ty)
                cg_error(lb->line,
                         "switch on %s: use integer literals, not enum "
                         "variants",
                         scrut_t);
            if (!strcmp(scrut_t, "u64")) {
                /* u64 is the one width whose literals can exceed i64:
                 * compare bit patterns, which are equal exactly when
                 * the values are. Any pattern fits. */
                unsigned long long u;
                if (!switch_u64_label_value(lb, &u))
                    cg_error(lb->line,
                             "case labels must be integer literals (got a "
                             "non-constant expression)");
                long long bits = (long long)u;
                for (int s = 0; s < *nseen; s++)
                    if (seen_ints[s] == bits)
                        cg_error(lb->line, "duplicate case value");
                seen_ints[(*nseen)++] = bits;
                continue;
            }
            if (!switch_int_label_value(lb, &v)) {
                if (lb->kind == EX_INT && lb->as.int_lit.big_u64)
                    cg_error(lb->line,
                             "case value does not fit in %s", scrut_t);
                cg_error(lb->line,
                         "case labels must be integer literals (got a "
                         "non-constant expression)");
            }
            if (!fits_in(scrut_t, v))
                cg_error(lb->line,
                         "case value %lld does not fit in %s", v, scrut_t);
            for (int s = 0; s < *nseen; s++)
                if (seen_ints[s] == v)
                    cg_error(lb->line, "duplicate case value %lld", v);
            seen_ints[(*nseen)++] = v;
        } else if (kind == 2) {
            if (lb->kind != EX_BOOL)
                cg_error(lb->line,
                         "case labels must be 'true' or 'false' when "
                         "switching on bool");
            long long v = lb->as.bool_lit.value;
            for (int s = 0; s < *nseen; s++)
                if (seen_ints[s] == v)
                    cg_error(lb->line, "duplicate case value");
            seen_ints[(*nseen)++] = v;
        } else if (kind == 3) {
            if (lb->kind != EX_STRING)
                cg_error(lb->line,
                         "case labels must be string literals when "
                         "switching on str");
            for (int s = 0; s < *nseen; s++)
                if (!strcmp(seen_strs[s], lb->as.str_lit.value))
                    cg_error(lb->line, "duplicate case value \"%s\"",
                             lb->as.str_lit.value);
            seen_strs[(*nseen)++] = lb->as.str_lit.value;
        } else {
            if (lb->kind != EX_INT || !lb->as.int_lit.enum_ty ||
                strcmp(lb->as.int_lit.enum_ty, scrut_t))
                cg_error(lb->line,
                         "case labels must be %s variants when switching "
                         "on %s",
                         ed->name, scrut_t);
            long long v = lb->as.int_lit.value;
            for (int s = 0; s < *nseen; s++)
                if (seen_ints[s] == v)
                    cg_error(lb->line, "duplicate case variant");
            seen_ints[(*nseen)++] = v;
        }
    }
    return 1;
}

/* Shared validation for statement and expression switch: the
 * scrutinee type must be switchable, every label a literal of that
 * type with no duplicates, and an enum switch without `default` must
 * cover every variant. label_groups[i] holds arm i's labels;
 * group_counts[i] its count. Returns the scrutinee kind (1/2/3/4). */
int switch_validate(CG *cg, const char *scrut_t, Expr ***label_groups,
                    int *group_counts, char ***bindings_arr,
                    int *nbindings_arr, int *has_parens_arr,
                    int ngroups, int has_default, int line) {
    int kind = switch_kind(cg, scrut_t);
    if (!kind)
        cg_error(line,
                 "switch scrutinee must be an integer, bool, str, or enum "
                 "(got %s)",
                 scrut_t);
    EnumDef *ed = kind == 4 ? enum_find_canon(cg, scrut_t) : NULL;
    int total = 0;
    for (int i = 0; i < ngroups; i++)
        total += group_counts[i];
    long long *seen_ints = total
                                ? (long long *)xmalloc(sizeof(long long) *
                                                       (size_t)total)
                                : NULL;
    const char **seen_strs = total
                                 ? (const char **)xmalloc(sizeof(char *) *
                                                          (size_t)total)
                                 : NULL;
    int nseen = 0;
    for (int i = 0; i < ngroups; i++)
        switch_check_labels(kind, scrut_t, ed, label_groups[i],
                            group_counts[i], seen_ints, seen_strs, &nseen);
    for (int i = 0; i < ngroups; i++) {
        int hp = has_parens_arr ? has_parens_arr[i] : 0;
        int nb = nbindings_arr ? nbindings_arr[i] : 0;
        char **bs = bindings_arr ? bindings_arr[i] : NULL;
        int arm_line = group_counts[i] > 0 ? label_groups[i][0]->line : line;
        if (!ed || !ed->has_payload) {
            if (hp || nb > 0)
                cg_error(arm_line,
                         "pattern bindings are only allowed when switching on "
                         "a tagged enum");
            continue;
        }
        if (hp && group_counts[i] > 1)
            cg_error(arm_line,
                     "switch case with payload bindings cannot be combined "
                     "with multiple labels");
        for (int j = 0; j < group_counts[i]; j++) {
            long long vval = label_groups[i][j]->as.int_lit.value;
            int vidx = -1;
            for (int k = 0; k < ed->nvariants; k++) {
                if (ed->values[k] == vval) {
                    vidx = k;
                    break;
                }
            }
            if (vidx < 0)
                continue;
            int nf = ed->v_ntypes[vidx];
            if (nf > 0 && group_counts[i] > 1)
                cg_error(label_groups[i][j]->line,
                         "payload variant '%s.%s' cannot be combined with "
                         "other labels in one 'case'",
                         ed->name, ed->variants[vidx]);
            if (nf > 0 && !hp)
                cg_error(label_groups[i][j]->line,
                         "variant '%s.%s' has %d payload field(s); bind or "
                         "ignore with '%s.%s(...)'",
                         ed->name, ed->variants[vidx], nf, ed->name,
                         ed->variants[vidx]);
            if (nf == 0 && hp)
                cg_error(arm_line,
                         "unit variant '%s.%s' takes no pattern parentheses; "
                         "write '%s.%s'",
                         ed->name, ed->variants[vidx], ed->name,
                         ed->variants[vidx]);
            if (hp && nb != nf)
                cg_error(arm_line,
                         "variant '%s.%s' has %d payload field(s), but pattern "
                         "binds %d",
                         ed->name, ed->variants[vidx], nf, nb);
            if (hp) {
                for (int a = 0; a < nb; a++) {
                    if (!strcmp(bs[a], "_"))
                        continue;
                    for (int b = 0; b < a; b++) {
                        if (!strcmp(bs[a], bs[b]))
                            cg_error(arm_line,
                                     "duplicate binding name '%s' in switch "
                                     "pattern",
                                     bs[a]);
                    }
                }
            }
        }
    }
    if (kind == 4 && !has_default) {
        for (int v = 0; v < ed->nvariants; v++) {
            int found = 0;
            for (int s = 0; s < nseen; s++)
                if (seen_ints[s] == ed->values[v])
                    found = 1;
            if (!found)
                cg_error(line,
                         "switch on enum %s is missing variant '%s' (add "
                         "it or a 'default' arm)",
                         ed->name, ed->variants[v]);
        }
    }
    return kind;
}

/* C constant for an int/bool/enum case label (labels are validated
 * literals by switch_validate, so this cannot fail). A big_u64 label
 * (only valid on a u64 scrutinee) prints as an unsigned decimal. */
char *switch_label_c_const(Expr *lb) {
    if (lb->kind == EX_BOOL)
        return xstrdup(lb->as.bool_lit.value ? "1" : "0");
    if (lb->kind == EX_INT && lb->as.int_lit.big_u64)
        return xasprintf("%lluULL",
                         (unsigned long long)lb->as.int_lit.value);
    long long v;
    if (switch_int_label_value(lb, &v))
        return xasprintf("%lld", v);
    return xstrdup("0"); /* unreachable: validated */
}
