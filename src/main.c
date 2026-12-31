/* slangc - the slang compiler driver.
 *
 * Pipeline: read .sl file -> lex -> parse -> generate C -> invoke cc.
 *
 * Usage:
 *   slangc <file.sl>              compile to an executable
 *   slangc <file.sl> -o <name>    choose the output name
 *   slangc <file.sl> --emit-c     only write the generated C file
 *   slangc <file.sl> --keep-c     keep the generated C file after compiling
 *   slangc <file.sl> --run        compile and immediately run the result
 *   slangc <file.sl> --dev        a fast, unoptimized development build
 *   slangc new <name>|.           scaffold a new project
 *   slangc get [file.sl|dir]      resolve dependencies, write slang.lock
 *   slangc --version              print the version
 */

#include "common.h"
#include "diag.h"
#include "loader.h"
#include "lexer.h"
#include "parser.h"
#include "codegen.h"
#include "cheader.h"
#include "codegen/mir.h"
#include "rtpath.h"
#include "project.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#ifndef SLANG_VERSION
#define SLANG_VERSION "0.4.10"
#endif

int cmd_doc(int argc, char **argv); /* doc.c */
int cmd_bind(int argc, char **argv); /* cbind.c */

static void print_usage(void) {
    fputs("usage: slangc <file.sl> [-o <name>] [--target <triple>] [--static]\n"
          "              [--cc <cmd>] [--sysroot <dir>] [--emit-c] [--keep-c]\n"
          "              [--run] [--dev] [--race] [--asan] [--mem-verify]\n"
          "              [--warn-races]\n"
          "              [--json] [--dump-mir] [--lib shared|static]\n"
          "       --lib <kind>: a C library of its 'extern fn .. { }' functions,\n"
          "                     and a header; -o libfoo names it foo\n"
          "       --target <t>: target triple or alias (linux-amd64, linux-arm64,\n"
          "                     linux-amd64-gnu, linux-arm64-gnu, darwin-arm64, darwin-amd64);\n"
          "                     also SLANG_TARGET\n"
          "       --static: static link (default for musl targets); also SLANG_STATIC=1\n"
          "       --cc <cmd>: C compiler command (e.g. 'zig cc'); also SLANG_CC\n"
          "       --sysroot <dir>: extra -I<dir>/include -L<dir>/lib for cross libs; also SLANG_SYSROOT\n"
          "       --dev: unoptimized, for edit-and-rerun (zokor watch); also SLANG_DEV=1\n"
          "       --race: compile/run with ThreadSanitizer data-race detection; also SLANG_RACE=1\n"
          "       --asan: compile/run with AddressSanitizer, every RC block through malloc/free\n"
          "               so use-after-free and double free are reported; also SLANG_ASAN=1;\n"
          "               with --dev, the split cached build at -O0\n"
          "       --warn-races: warn where two tasks may use a value at once with no mutex;\n"
          "               `// unguarded: <why>` on the line silences one, --warn-races=all\n"
          "               covers the standard library too\n"
          "       --mem-verify: track live allocations and verify zero leaks at exit; also SLANG_MEM_VERIFY=1\n"
          "       --json: compile errors as JSON lines on stderr, one per error\n"
          "       slangc new <name>|.        scaffold a project here or in <name>\n"
          "       slangc get [file.sl|dir]   resolve deps, write slang.lock\n"
          "       slangc test [dir] [--run substr] [-v] [--keep] [--race] [--asan]   run test_* functions in *_test.sl\n"
          "       slangc doc [<pkg>[.<name>]]   a package's API: signatures and doc comments\n"
          "       slangc bind <header.h> [-o file.sl] [--link lib]   slang declarations for a C header\n"
          "       slangc --version",
          stderr);
    fputc(10, stderr);
}

static void write_file(const char *path, const char *data, size_t len);
/* Set by `slangc test` (test_cmd): the frame cache key for its runner, in
 * place of the runner's path, which is a new temporary directory every
 * time. See frame_cache_path. */
static char *frame_cache_test_key = NULL;
static int race_build = 0;
/* --asan: AddressSanitizer, with the RC allocator's thread caches off
   (SL_RC_NO_TCACHE) so ASan sees every block's malloc and free. */
static int asan_build = 0;
/* --dev --asan keeps the split, cached build: the runtime object and every
   unit are compiled at -O0 with these added. They are part of the flags
   each cache entry is keyed by, so ASan objects never mix with plain ones. */
#define DEV_ASAN_CFLAGS \
    " -g -fno-omit-frame-pointer -fsanitize=address -DSL_RC_NO_TCACHE=1"
static const char *target_triple = NULL;
static const char *cc_override = NULL;
static const char *sysroot_dir = NULL;
static int static_build = 0;
static int mem_verify = 0;
/* --lib shared|static */
enum { LIB_NONE, LIB_SHARED, LIB_STATIC };
static int lib_kind = LIB_NONE;

/* What every C file of a library is compiled with: only the functions it
 * exports are visible, so two slang libraries can share a process. */
#define LIB_CFLAGS "-fPIC -fvisibility=hidden -DSL_LIB=1 "

static int build(const char *input, const char *outname, int emit_c,
                 int keep_c, int run, int want_mir_dump);

/* ---- slangc new -----------------------------------------------------
 *
 * Scaffolding lives in the compiler rather than a companion tool
 * because the compiler already OWNS both formats: project.c parses
 * slang.project and writes slang.lock. A separate `slang-init` would
 * have to reimplement a grammar it does not control, and would drift
 * from it on the first change.
 *
 * It deliberately does NOT write slang.lock. The lock is derived --
 * `slangc get` generates it from the pins in slang.project -- and a
 * lock file for a project with no dependencies records nothing. Cargo
 * and Go draw the same line: `cargo new` writes Cargo.toml but not
 * Cargo.lock, `go mod init` writes go.mod but not go.sum. */

static int valid_pkg_name(const char *n) {
    if (!n || !*n)
        return 0;
    if (!isalpha((unsigned char)n[0]) && n[0] != '_')
        return 0;
    for (const char *p = n; *p; p++)
        if (!isalnum((unsigned char)*p) && *p != '_')
            return 0;
    return 1;
}

static int exists(const char *p) {
    struct stat st;
    return stat(p, &st) == 0;
}

static int cmd_new(const char *arg) {
    char dirbuf[4096];
    const char *dir;
    char namebuf[256];
    const char *name;

    if (!arg) {
        fputs("slang: usage: slangc new <name>|.\n", stderr);
        return 1;
    }

    if (!strcmp(arg, ".")) {
        if (!getcwd(dirbuf, sizeof(dirbuf))) {
            fputs("slang: cannot determine working directory\n", stderr);
            return 1;
        }
        dir = dirbuf;
        const char *slash = strrchr(dir, '/');
        snprintf(namebuf, sizeof(namebuf), "%s", slash ? slash + 1 : dir);
        /* A directory may legally be called "my-app"; a package may not.
           Translate rather than refuse, since the user did not choose
           this name as a package name. */
        for (char *q = namebuf; *q; q++)
            if (!isalnum((unsigned char)*q) && *q != '_')
                *q = '_';
        name = namebuf;
    } else {
        dir = arg;
        const char *slash = strrchr(arg, '/');
        name = slash ? slash + 1 : arg;
        if (mkdir(dir, 0755) != 0 && !exists(dir)) {
            fputs("slang: cannot create directory: ", stderr);
            fputs(dir, stderr);
            fputc(10, stderr);
            return 1;
        }
    }

    if (!valid_pkg_name(name)) {
        fputs("slang: '", stderr);
        fputs(name, stderr);
        fputs("' is not a usable package name (letters, digits and "
              "underscore; must not start with a digit)\n", stderr);
        return 1;
    }

    char *proj = xasprintf("%s/slang.project", dir);
    if (exists(proj)) {
        fputs("slang: ", stderr);
        fputs(proj, stderr);
        fputs(" already exists -- refusing to overwrite\n", stderr);
        return 1;
    }

    char *pbody = xasprintf("name %s\nversion 0.1.0\n", name);
    write_file(proj, pbody, strlen(pbody));

    char *mainsl = xasprintf("%s/main.sl", dir);
    if (!exists(mainsl)) {
        char *mbody = xasprintf(
            "// %s\n"
            "//\n"
            "// Build and run:  slangc main.sl --run\n"
            "// Add a package:  add a `pkg` line to slang.project, then\n"
            "//                 `slangc get` to write slang.lock\n"
            "\n"
            "println(\"hello from %s\");\n",
            name, name);
        write_file(mainsl, mbody, strlen(mbody));
    }

    char *ign = xasprintf("%s/.gitignore", dir);
    if (!exists(ign)) {
        const char *ibody =
            "# slangc writes the binary next to the source it compiled,\n"
            "# and keeps generated C only with --keep-c.\n"
            "main\n"
            "*.gen.c\n";
        write_file(ign, ibody, strlen(ibody));
    }

    fputs("created ", stdout);
    fputs(proj, stdout);
    fputc(10, stdout);
    fputs("created ", stdout);
    fputs(mainsl, stdout);
    fputc(10, stdout);
    fputs("\nnext:  ", stdout);
    if (strcmp(arg, ".")) {
        fputs("cd ", stdout);
        fputs(dir, stdout);
        fputs(" && ", stdout);
    }
    fputs("slangc main.sl --run\n", stdout);
    return 0;
}

static void write_two_parts(const char *path, const char *a, size_t alen,
                            const char *b, size_t blen) {
    FILE *f = fopen(path, "wb");
    if (!f || (alen && fwrite(a, 1, alen, f) != alen) ||
        (blen && fwrite(b, 1, blen, f) != blen) || fclose(f) != 0) {
        if (f)
            fclose(f);
        remove(path);
        fputs("slang: cannot write file: ", stderr);
        fputs(path, stderr);
        fputc(10, stderr);
        exit(1);
    }
}

static char *read_text_file(const char *path) {
    FILE *f = fopen(path, "rb");
    if (!f)
        return xstrdup("");
    StrBuf sb;
    sb_init(&sb);
    char buf[4096];
    size_t n;
    while ((n = fread(buf, 1, sizeof(buf), f)) > 0)
        sb_append_n(&sb, buf, n);
    fclose(f);
    return sb.data ? sb.data : xstrdup("");
}

static void write_file(const char *path, const char *data, size_t len) {
    FILE *f = fopen(path, "wb");
    if (!f) {
        fputs("slang: cannot write file: ", stderr);
        fputs(path, stderr);
        fputc(10, stderr);
        exit(1);
    }
    fwrite(data, 1, len, f);
    fclose(f);
}

/* Strip directory and extension: "dir/foo.sl" -> "foo" */
static char *derive_stem(const char *path) {
    const char *base = strrchr(path, '/');
    base = base ? base + 1 : path;
    char *stem = xstrdup(base);
    char *dot = strrchr(stem, '.');
    if (dot && dot != stem)
        *dot = '\0';
    return stem;
}

/* ---- finding OpenSSL -------------------------------------------------
 *
 * `net` over TLS, `crypto` and `httpc` over https compile against
 * OpenSSL. pkg-config used to be the only way slangc looked for it, and
 * when pkg-config was not on PATH -- or could not see a keg-only Homebrew
 * install -- the first a user heard of it was the C compiler's
 * "'openssl/err.h' file not found", which does not say what to do. Found
 * while verifying the v0.2.0 tarball, on a machine whose Homebrew lives at
 * /usr/local/Homebrew rather than either standard prefix.
 *
 * Tried in order, first hit wins:
 *   1. OPENSSL_DIR       an explicit answer beats every guess
 *   2. pkg-config        what a correctly configured machine already has
 *   3. known prefixes    Homebrew on Apple Silicon, Intel, and the older
 *                        /usr/local/Homebrew layout; MacPorts
 *   4. brew --prefix     a Homebrew installed somewhere unusual
 *   5. system headers    Linux distributions: no flags needed at all
 * A prefix counts only if include/openssl/ssl.h is really there, so a
 * stale directory is skipped rather than handed to the compiler.
 *
 * Nothing found is NOT an error here. A compiler can have include paths
 * this cannot see (CPATH, a sysroot, a wrapper script), so refusing to
 * compile would block working setups. The result is instead remembered,
 * and if compilation then fails, slangc explains the likely cause. */

static int openssl_prefix_ok(const char *prefix) {
    char path[4096];
    snprintf(path, sizeof(path), "%s/include/openssl/ssl.h", prefix);
    return exists(path);
}

static void openssl_flags_for_prefix(char *out, size_t n, const char *prefix) {
    snprintf(out, n, "-I%s/include -L%s/lib -lssl -lcrypto", prefix, prefix);
}

/* Runs `cmd` and keeps its first line in `out`. Returns 1 only when the
 * command exited 0 and printed something: pkg-config prints nothing to
 * stdout when it fails, and a bare "-lssl -lcrypto" from a fallback path
 * must not be mistaken for a real answer. */
static int first_line_of(const char *cmd, char *out, size_t n) {
    FILE *f = popen(cmd, "r");
    if (!f)
        return 0;
    int got = fgets(out, (int)n, f) != NULL;
    int status = pclose(f);
    if (!got || status != 0)
        return 0;
    size_t len = strlen(out);
    while (len && (out[len - 1] == '\n' || out[len - 1] == '\r'))
        out[--len] = '\0';
    return len > 0;
}

/* Resolve short target aliases or pass a canonical triple through. */
static int resolve_target_triple(const char *raw, char *out, size_t n) {
    static const struct {
        const char *alias;
        const char *triple;
    } aliases[] = {
        {"linux-amd64", "x86_64-linux-musl"},
        {"linux-x86_64", "x86_64-linux-musl"},
        {"linux-arm64", "aarch64-linux-musl"},
        {"linux-aarch64", "aarch64-linux-musl"},
        {"linux-amd64-gnu", "x86_64-linux-gnu"},
        {"linux-x86_64-gnu", "x86_64-linux-gnu"},
        {"linux-arm64-gnu", "aarch64-linux-gnu"},
        {"linux-aarch64-gnu", "aarch64-linux-gnu"},
        {"darwin-arm64", "aarch64-macos"},
        {"macos-arm64", "aarch64-macos"},
        {"darwin-amd64", "x86_64-macos"},
        {"macos-amd64", "x86_64-macos"},
        {"darwin-x86_64", "x86_64-macos"},
        {"macos-x86_64", "x86_64-macos"},
    };
    if (!raw || !*raw)
        return 0;
    for (size_t i = 0; i < sizeof(aliases) / sizeof(aliases[0]); i++) {
        if (!strcmp(raw, aliases[i].alias)) {
            snprintf(out, n, "%s", aliases[i].triple);
            return 1;
        }
    }
    if (strchr(raw, '-')) {
        snprintf(out, n, "%s", raw);
        return 1;
    }
    return 0;
}

static int target_is_darwin(const char *triple) {
    if (!triple) {
#if defined(__APPLE__)
        return 1;
#else
        return 0;
#endif
    }
    return strstr(triple, "darwin") != NULL || strstr(triple, "macos") != NULL;
}

static int target_is_linux(const char *triple) {
    if (!triple) {
#if defined(__linux__)
        return 1;
#else
        return 0;
#endif
    }
    return strstr(triple, "linux") != NULL;
}

static int target_is_musl(const char *triple) {
    if (!triple) {
#if defined(__linux__) && !defined(__GLIBC__)
        return 1;
#else
        return 0;
#endif
    }
    return strstr(triple, "musl") != NULL;
}

static int target_matches_host(const char *triple) {
    if (!triple || !*triple)
        return 1;
#if defined(__APPLE__)
    if (!target_is_darwin(triple))
        return 0;
#elif defined(__linux__)
    if (!target_is_linux(triple))
        return 0;
#else
    return 0;
#endif
#if defined(__x86_64__) || defined(_M_X64)
    return !strncmp(triple, "x86_64-", 7) || !strncmp(triple, "amd64-", 6);
#elif defined(__aarch64__) || defined(__arm64__)
    return !strncmp(triple, "aarch64-", 8) || !strncmp(triple, "arm64-", 6);
#else
    return 0;
#endif
}

static int command_on_path(const char *cmd) {
    if (!cmd || !*cmd)
        return 0;
    char tok[PATH_MAX];
    size_t i = 0;
    while (cmd[i] && !isspace((unsigned char)cmd[i]) && i + 1 < sizeof(tok)) {
        tok[i] = cmd[i];
        i++;
    }
    tok[i] = '\0';
    if (!tok[0])
        return 0;
    if (strchr(tok, '/'))
        return access(tok, X_OK) == 0;
    const char *path = getenv("PATH");
    if (!path)
        return 0;
    const char *p = path;
    while (*p) {
        const char *colon = strchr(p, ':');
        size_t len = colon ? (size_t)(colon - p) : strlen(p);
        if (len > 0 && len + strlen(tok) + 2 < PATH_MAX) {
            char full[PATH_MAX];
            memcpy(full, p, len);
            full[len] = '/';
            memcpy(full + len + 1, tok, strlen(tok) + 1);
            if (access(full, X_OK) == 0)
                return 1;
        }
        if (!colon)
            break;
        p = colon + 1;
    }
    return 0;
}

static int find_cached_zig(char *out, size_t n) {
    const char *env = getenv("SLANG_CACHE");
    if (env && env[0]) {
        snprintf(out, n, "%s/zig/zig", env);
        return access(out, X_OK) == 0;
    }
    const char *home = getenv("HOME");
    if (home && home[0]) {
        snprintf(out, n, "%s/.cache/slang/zig/zig", home);
        return access(out, X_OK) == 0;
    }
    return 0;
}

static int cc_accepts_target_flag(const char *cc_cmd) {
    char tok[PATH_MAX];
    size_t i = 0;
    while (cc_cmd[i] && !isspace((unsigned char)cc_cmd[i]) &&
           i + 1 < sizeof(tok)) {
        tok[i] = cc_cmd[i];
        i++;
    }
    tok[i] = '\0';
    const char *slash = strrchr(tok, '/');
    const char *base = slash ? slash + 1 : tok;
    return strstr(base, "zig") != NULL || strstr(base, "clang") != NULL;
}

static int resolve_cc(char *out, size_t n) {
    if (cc_override && *cc_override) {
        snprintf(out, n, "%s", cc_override);
        return 1;
    }
    char zig_bin[PATH_MAX];
    if (target_triple && *target_triple) {
        if (command_on_path("zig")) {
            snprintf(out, n, "zig cc");
            return 1;
        }
        if (find_cached_zig(zig_bin, sizeof(zig_bin))) {
            snprintf(out, n, "'%s' cc", zig_bin);
            return 1;
        }
        if (target_is_linux(target_triple)) {
            char gcc_name[256];
            snprintf(gcc_name, sizeof(gcc_name), "%s-gcc", target_triple);
            if (command_on_path(gcc_name)) {
                snprintf(out, n, "%s", gcc_name);
                return 1;
            }
        }
        fprintf(stderr,
                "slang: cross-compiling for '%s' requires zig "
                "(e.g. brew install zig or https://ziglang.org/download/) "
                "or --cc / SLANG_CC\n",
                target_triple);
        return 0;
    }
    if (command_on_path("cc")) {
        snprintf(out, n, "cc");
        return 1;
    }
    if (command_on_path("clang")) {
        snprintf(out, n, "clang");
        return 1;
    }
    if (command_on_path("gcc")) {
        snprintf(out, n, "gcc");
        return 1;
    }
    if (command_on_path("zig")) {
        snprintf(out, n, "zig cc");
        return 1;
    }
    if (find_cached_zig(zig_bin, sizeof(zig_bin))) {
        snprintf(out, n, "'%s' cc", zig_bin);
        return 1;
    }
    fputs("slang: no C compiler found (tried cc, clang, gcc, zig); install "
          "a C toolchain or pass --cc / SLANG_CC\n",
          stderr);
    return 0;
}

/* Fills `out` with compiler flags for OpenSSL. Returns where they came
 * from, or NULL when no install was located and plain -lssl -lcrypto is
 * a hope rather than an answer. */
static const char *find_openssl(char *out, size_t n) {
    const char *dir = getenv("OPENSSL_DIR");
    if (dir && *dir) {
        if (openssl_prefix_ok(dir)) {
            openssl_flags_for_prefix(out, n, dir);
            return "OPENSSL_DIR";
        }
        fprintf(stderr,
                "slang: warning: OPENSSL_DIR=%s has no include/openssl/ssl.h; "
                "looking elsewhere\n", dir);
    }

    if (target_triple &&
        (!target_matches_host(target_triple) || target_is_musl(target_triple))) {
        snprintf(out, n, "-lssl -lcrypto");
        if (sysroot_dir && openssl_prefix_ok(sysroot_dir))
            return sysroot_dir;
        return NULL;
    }

    if (first_line_of("pkg-config --cflags --libs openssl 2>/dev/null", out, n))
        return "pkg-config";

    static const char *const prefixes[] = {
        "/opt/homebrew/opt/openssl@3",       /* Homebrew, Apple Silicon */
        "/opt/homebrew/opt/openssl",
        "/usr/local/opt/openssl@3",          /* Homebrew, Intel */
        "/usr/local/opt/openssl",
        "/usr/local/Homebrew/opt/openssl@3", /* older Homebrew layout */
        "/usr/local/Homebrew/opt/openssl",
        "/opt/local",                        /* MacPorts */
        NULL,
    };
    for (int i = 0; prefixes[i]; i++) {
        if (openssl_prefix_ok(prefixes[i])) {
            openssl_flags_for_prefix(out, n, prefixes[i]);
            return prefixes[i];
        }
    }

    char brew[4096];
    if (first_line_of("brew --prefix openssl@3 2>/dev/null", brew, sizeof(brew)) &&
        openssl_prefix_ok(brew)) {
        openssl_flags_for_prefix(out, n, brew);
        return "brew --prefix";
    }

    snprintf(out, n, "-lssl -lcrypto");
    if (exists("/usr/include/openssl/ssl.h") ||
        exists("/usr/local/include/openssl/ssl.h"))
        return "system headers";
    return NULL;
}

static int cmd_get(const char *hint) {
    char start[PATH_MAX];
    if (hint && hint[0]) {
        if (!realpath(hint, start)) {
            fputs("slang: cannot resolve '", stderr);
            fputs(hint, stderr);
            fputs("'\n", stderr);
            return 1;
        }
        struct stat st;
        if (stat(start, &st) == 0 && S_ISREG(st.st_mode)) {
            char *slash = strrchr(start, '/');
            if (slash) {
                if (slash == start)
                    start[1] = '\0';
                else
                    *slash = '\0';
            }
        }
    } else if (!getcwd(start, sizeof(start))) {
        fputs("slang: cannot determine working directory\n", stderr);
        return 1;
    }
    char *root = project_find_root(start);
    if (!root) {
        fputs("slang: no slang.project found\n", stderr);
        return 1;
    }
    SlProject *p = project_load(root);
    project_get(p);
    fputs("wrote ", stdout);
    fputs(root, stdout);
    fputs("/slang.lock\n", stdout);
    return 0;
}

/* ---- slangc test ----------------------------------------------------
 *
 * Go's shape, because it is proven and server developers already know it:
 *
 *   - test files are *_test.sl, and a normal build never sees them;
 *   - a test is `fn test_name()` in a test file, inside the package it
 *     tests, so it can reach that package's private functions;
 *   - a test fails by panicking: assert(cond, msg) or panic(msg).
 *
 * Each test runs in its OWN task and is joined before the next starts, so
 * a failure is a joined task's err -- reported with the test's name and
 * the location of the assert -- and the run carries on. Tests run one at a
 * time on purpose: output stays in order, and nothing is concurrent that
 * the test did not make concurrent itself.
 *
 * How: discover the test functions, generate a runner program that
 * imports the package under test and calls each one, and compile it with
 * the ordinary pipeline. The loader's test mode (loader.c) is what adds
 * the test files, exports the test functions to the runner, and -- for a
 * program rather than a library -- drops the top-level statements, since
 * the runner is main now. */

static int ends_with(const char *s, const char *suffix) {
    size_t a = strlen(s), b = strlen(suffix);
    return a >= b && !strcmp(s + a - b, suffix);
}

/* Relative path from directory `from` to directory `to`, both absolute
 * and canonical. Imports resolve relative to the importing file, so this
 * is how the runner, which lives in a temporary directory, reaches the
 * package under test without the language gaining absolute imports. */
static char *relative_path(const char *from, const char *to) {
    const char *a = from, *b = to;
    const char *last_common = from;
    while (*a && *b && *a == *b) {
        if (*a == '/')
            last_common = a;
        a++;
        b++;
    }
    if ((*a == '\0' && (*b == '/' || *b == '\0')) ||
        (*b == '\0' && *a == '/'))
        last_common = a;
    const char *rest_from = from + (last_common - from);
    const char *rest_to = to + (last_common - from);
    StrBuf sb;
    sb_init(&sb);
    for (const char *q = rest_from; *q; q++)
        if (*q == '/')
            sb_append(&sb, sb.len ? "/.." : "..");
    if (*rest_to == '/')
        rest_to++;
    if (*rest_to) {
        if (sb.len)
            sb_append(&sb, "/");
        sb_append(&sb, rest_to);
    }
    if (!sb.len)
        sb_append(&sb, ".");
    return sb.data;
}

static int cmd_test(int argc, char **argv) {
    const char *target = ".";
    const char *filter = NULL;
    int keep = 0;
    int verbose = 0;
    for (int i = 2; i < argc; i++) {
        if (!strcmp(argv[i], "--keep")) {
            keep = 1;   /* keep the generated runner, and say where */
        } else if (!strcmp(argv[i], "-v")) {
            verbose = 1; /* a line for every passing test, too */
        } else if (!strcmp(argv[i], "--race")) {
            race_build = 1;
        } else if (!strcmp(argv[i], "--asan")) {
            asan_build = 1;
        } else if (!strncmp(argv[i], "--mem=", 6)) {
            const char *m = argv[i] + 6;
            /* reference counting is the only mode: tritier is accepted */
            if (!strcmp(m, "gc")) {
                fputs("slang: --mem=gc was removed with the tracing collector; programs use reference counting (--mem=tritier, the default), and gc mode now frees nothing\n", stderr);
                return 1;
            } else if (strcmp(m, "tritier")) {
                fprintf(stderr, "slang: unknown --mem mode '%s' (expected 'tritier')\n", m);
                return 1;
            }
            codegen_set_mem_verify(mem_verify);
        } else if (!strcmp(argv[i], "--warn-races")) {
            codegen_set_warn_races(1);
        } else if (!strcmp(argv[i], "--warn-races=all")) {
            codegen_set_warn_races(2);
        } else if (!strcmp(argv[i], "--mem-verify")) {
            mem_verify = 1;
            codegen_set_mem_verify(mem_verify); /* compile/run test runner with ThreadSanitizer */
        } else if (!strcmp(argv[i], "--run")) {
            if (i + 1 >= argc) {
                fputs("slang: --run needs a substring of the test names to run\n",
                      stderr);
                return 2;
            }
            filter = argv[++i];
        } else if (argv[i][0] == '-') {
            fprintf(stderr, "slang: unknown option for test: %s\n", argv[i]);
            return 2;
        } else {
            target = argv[i];
        }
    }

    char treal[PATH_MAX];
    if (!realpath(target, treal)) {
        fprintf(stderr, "slang: cannot find '%s'\n", target);
        return 2;
    }
    struct stat st;
    if (stat(treal, &st) == 0 && S_ISREG(st.st_mode)) {
        char *slash = strrchr(treal, '/');
        if (slash)
            *slash = '\0';
    }

    DIR *d = opendir(treal);
    if (!d) {
        fprintf(stderr, "slang: cannot open '%s'\n", treal);
        return 2;
    }
    char **files = NULL;
    int nfiles = 0;
    struct dirent *ent;
    while ((ent = readdir(d)) != NULL) {
        if (ends_with(ent->d_name, "_test.sl") && strlen(ent->d_name) > 8) {
            files = (char **)xrealloc(files, (nfiles + 1) * sizeof(char *));
            files[nfiles++] = xstrdup(ent->d_name);
        }
    }
    closedir(d);
    if (nfiles == 0) {
        printf("no test files (*_test.sl) in %s\n", treal);
        return 0;
    }
    for (int i = 0; i < nfiles; i++)          /* stable, readable order */
        for (int j = i + 1; j < nfiles; j++)
            if (strcmp(files[i], files[j]) > 0) {
                char *t = files[i];
                files[i] = files[j];
                files[j] = t;
            }

    char **tests = NULL;
    int ntests = 0, nfound = 0;
    for (int i = 0; i < nfiles; i++) {
        char fpath[PATH_MAX];
        snprintf(fpath, sizeof(fpath), "%s/%s", treal, files[i]);
        char *src = read_entire_file(fpath);
        Lexer lx;
        lexer_init(&lx, src);
        int tcap = 256, tcount = 0;
        Token *toks = (Token *)xmalloc(tcap * sizeof(Token));
        for (;;) {
            if (tcount == tcap) {
                tcap *= 2;
                toks = (Token *)xrealloc(toks, tcap * sizeof(Token));
            }
            toks[tcount++] = lexer_next(&lx);
            if (toks[tcount - 1].type == T_EOF)
                break;
        }
        Program *prog = parse_program(toks, tcount);
        for (int k = 0; k < prog->nfuncs; k++) {
            FuncDecl *f = prog->funcs[k];
            if (strncmp(f->name, "test_", 5))
                continue;
            /* A test takes nothing and returns nothing: anything else was
               meant as a helper, and silently skipping it would make a
               typo'd test pass by never running. */
            if (f->nparams != 0 || f->ret_type) {
                fprintf(stderr,
                        "slang: %s:%d: test function '%s' must take no "
                        "parameters and return nothing\n",
                        files[i], f->line, f->name);
                return 2;
            }
            nfound++;
            if (filter && !strstr(f->name, filter))
                continue;
            tests = (char **)xrealloc(tests, (ntests + 1) * sizeof(char *));
            tests[ntests++] = xstrdup(f->name);
        }
    }
    if (nfound == 0) {
        printf("no test_ functions in the *_test.sl files of %s\n", treal);
        return 0;
    }
    if (ntests == 0) {
        printf("no tests match \"%s\" (%d test%s in %s)\n", filter, nfound,
               nfound == 1 ? "" : "s", treal);
        return 0;
    }

    const char *tmp = getenv("TMPDIR");
    char tmpl[PATH_MAX];
    snprintf(tmpl, sizeof(tmpl), "%s/slangtest_XXXXXX",
             tmp && *tmp ? tmp : "/tmp");
    size_t tl = strlen(tmpl);
    if (tl > 16 && tmpl[tl - 17] == '/' && tmpl[tl - 18] == '/')
        memmove(tmpl + tl - 17, tmpl + tl - 16, 17);   /* TMPDIR ending in '/' */
    if (!mkdtemp(tmpl)) {
        fprintf(stderr, "slang: cannot create a temporary directory\n");
        return 2;
    }
    char tmpreal[PATH_MAX];
    if (!realpath(tmpl, tmpreal)) {
        fprintf(stderr, "slang: cannot resolve %s\n", tmpl);
        return 2;
    }

    StrBuf r;
    sb_init(&r);
    sb_append(&r, "import \"time\";\n");
    sb_append(&r, xasprintf("import \"%s\" as sltest_pkg;\n\n",
                            relative_path(tmpreal, treal)));
    sb_append(&r,
        "fn sltest_ms(d: duration) -> str {\n"
        "    let us = d / 1000;\n"
        "    if us < 1000 {\n"
        "        return to_str(us) + \"us\";\n"
        "    }\n"
        "    return to_str(us / 1000) + \"ms\";\n"
        "}\n\n"
        /* A passing test is silent unless -v: a run of 300 tests that all
           pass is one line, not 301, which is what a person skims and what
           an agent pays for in tokens. A failure always prints in full. */
        "fn sltest_report(name: str, r: result[bool, str], d: duration,\n"
        "                 verbose: bool) -> int {\n"
        "    guard let _passed = r else let e = err_of(r) {\n"
        "        println(\"FAIL \" + name + \" (\" + sltest_ms(d) + \")\");\n"
        "        println(\"     \" + e);\n"
        "        return 1;\n"
        "    }\n"
        "    if verbose {\n"
        "        println(\"ok   \" + name + \" (\" + sltest_ms(d) + \")\");\n"
        "    }\n"
        "    return 0;\n"
        "}\n\n");
    for (int i = 0; i < ntests; i++)
        sb_append(&r, xasprintf("fn sltest_run_%d() -> bool {\n"
                                "    sltest_pkg.%s();\n"
                                "    return true;\n"
                                "}\n\n", i, tests[i]));
    sb_append(&r, "let sltest_failed = 0;\nlet sltest_all = time.mono();\n");
    for (int i = 0; i < ntests; i++)
        sb_append(&r, xasprintf(
            "let sltest_t%d = time.mono();\n"
            "sltest_failed = sltest_failed + sltest_report(\"%s\", "
            "join_wait(spawn sltest_run_%d()), time.mono() - sltest_t%d, %s);\n",
            i, tests[i], i, i, verbose ? "true" : "false"));
    sb_append(&r, xasprintf(
        "let sltest_took = sltest_ms(time.mono() - sltest_all);\n"
        "if sltest_failed > 0 {\n"
        "    println(\"FAIL: \" + to_str(sltest_failed) + \" of %d failed (\" + sltest_took + \")\");\n"
        "    exit(1);\n"
        "}\n"
        "println(\"ok: %d passed (\" + sltest_took + \")\");\n",
        ntests, ntests));

    char runner_src[PATH_MAX], runner_bin[PATH_MAX];
    snprintf(runner_src, sizeof(runner_src), "%s/main.sl", tmpreal);
    snprintf(runner_bin, sizeof(runner_bin), "%s/runner", tmpreal);
    write_file(runner_src, r.data, r.len);

    loader_set_test_target(treal);
    frame_cache_test_key = xasprintf("%s\n%s", treal, filter ? filter : "");
    setenv("SLANG_TEST_RUNNER", "1", 1);
    int rc = build(runner_src, runner_bin, 0, keep, 1, 0);

    char gen[PATH_MAX];
    snprintf(gen, sizeof(gen), "%s.gen.c", runner_bin);
    if (keep || exists(gen)) {
        /* build keeps generated C only when compiling it failed -- then it
           is worth keeping, and the message above already names it. */
        fprintf(stderr, "slang: runner left in %s for inspection\n", tmpreal);
        return rc;
    }
    unlink(runner_src);
    unlink(runner_bin);
    rmdir(tmpreal);
    return rc;
}

/* The compile pipeline: load, generate C, compile, and optionally run.
 * main() reaches it after parsing flags; `slangc test` reaches it with a
 * generated runner as the input. */
/* ---- frame guards: measure with the C compiler, guard what needs it ----
 *
 * How big a function's C frame is depends on the C compiler, and it can be
 * far more than the generated code suggests: clang gives every call site its
 * own 8-byte spill slot and inlines callees into their caller, so a function
 * with about 250 call sites had a 4,200-byte frame and crashed on the 8KB task
 * stack, while gcc gave the same C a 240-byte one. slangc cannot know that
 * without asking the compiler, and estimating it would be wrong in one
 * direction or the other.
 *
 * So the first compile asks: -Wframe-larger-than=N makes both compilers
 * report the true frame of every function above N bytes (at compile time
 * on both, the release build carries no -flto; see the cc invocation
 * below). A slang function on that list is regenerated behind an entry guard
 * (sl_rt_stack_reserve) and the program is compiled again. Programs with no
 * such function -- almost all of them -- take the one compile they always
 * did, and pay nothing at run time. SLANG_FRAME_LIMIT overrides N (the tests
 * use a tiny one to put a guard on nearly every function). */

#define FRAME_LIMIT_DEFAULT 1536
#define FRAME_ROUNDS_MAX 3

/* ---- development builds (--dev, SLANG_DEV=1) ----
 *
 * The C compiled at -O0, without LTO: a 21k-line service (say) compiles its
 * 13.5 MB of C in 5 s instead of ~70 s, which is the difference between an
 * edit-and-rerun loop and a coffee break. The program is slower, so this is
 * for development only (zokor watch), never what is deployed.
 *
 * Unoptimized C has much bigger stack frames (say: 464 functions over 1 KB
 * at -O0, 22 at -O3; the largest 36 KB), and a task's stack grows only at
 * checkpoints. So a dev build is also compiled with SL_DEV_BUILD, which
 * gives tasks a bigger checkpoint margin (SL_TASK_GUARD_MARGIN,
 * runtime/sl_core.c), and its frame-guard limit rises to half that margin:
 * a function the guard does not cover, slang or the runtime's own, still
 * fits the margin with room to call others. */
#define DEV_FRAME_LIMIT_DEFAULT 8192
#define RACE_FRAME_LIMIT_DEFAULT 16384

static int dev_build = 0;

static int frame_limit(void) {
    const char *e = getenv("SLANG_FRAME_LIMIT");
    int v = e ? atoi(e) : 0;
    if (v > 0)
        return v;
    if (race_build || asan_build)
        return RACE_FRAME_LIMIT_DEFAULT;
    return dev_build ? DEV_FRAME_LIMIT_DEFAULT : FRAME_LIMIT_DEFAULT;
}

/* Run `cmd` through the shell with stderr folded into stdout; return its exit
 * status and all of its output. */
static int run_capture(const char *cmd, char **out_text) {
    StrBuf cap;
    sb_init(&cap);
    StrBuf full;
    sb_init(&full);
    sb_append(&full, "LC_ALL=C ");     /* ASCII quotes around names in gcc */
    sb_append(&full, cmd);
    sb_append(&full, " 2>&1");
    FILE *fp = popen(full.data, "r");
    if (!fp) {
        *out_text = xstrdup("");
        return -1;
    }
    char buf[4096];
    size_t n;
    while ((n = fread(buf, 1, sizeof(buf), fp)) > 0)
        sb_append_n(&cap, buf, n);
    int st = pclose(fp);
    *out_text = cap.data ? cap.data : xstrdup("");
    return st;
}

/* Compile the C file `src` names (link "./shim.c") and return its object,
 * or NULL after reporting why not. In a cached build the object is kept in
 * `obj_dir` under the hash of what it holds, so that one that did not change
 * does not cause a new link; otherwise the caller removes it. Never for
 * link-time optimisation, though cc_cmd may ask for it: its functions are
 * called from assembly (sl_rt_call_on_native), which Apple's linker does not
 * see, so it dropped them. */
static char *compile_link_source(const char *src, int i, const char *cc_cmd,
                                 const char *obj_dir) {
    if (!exists(src)) {
        fprintf(stderr, "slang: link: no such file: %s\n", src);
        return NULL;
    }
    if (strchr(src, '\'')) {
        fprintf(stderr, "slang: link: a path with a ' in it cannot be "
                        "compiled: %s\n", src);
        return NULL;
    }
    const char *tmp = getenv("TMPDIR");
    char *obj = xasprintf("%s/slang-link-%ld-%d.o",
                          obj_dir ? obj_dir : tmp && *tmp ? tmp : "/tmp",
                          (long)getpid(), i);
    char *cmd = xasprintf(
        "%s %s %s-fno-lto -c '%s' -o '%s'", cc_cmd,
        race_build   ? "-O1 -g -fno-omit-frame-pointer -fsanitize=thread"
        : asan_build ? "-O1 -g -fno-omit-frame-pointer -fsanitize=address"
        : dev_build  ? "-O0 -g"
                     : "-O2",
        lib_kind ? "-fPIC -fvisibility=hidden " : "", src, obj);
    char *said;
    int st = run_capture(cmd, &said);
    if (said[0])
        fputs(said, stderr);
    if (st != 0) {
        fprintf(stderr, "slang: could not compile %s\n", src);
        remove(obj);
        return NULL;
    }
    FILE *f = obj_dir ? fopen(obj, "rb") : NULL;
    if (!f)
        return obj;
    StrBuf held;
    sb_init(&held);
    char buf[4096];
    size_t n;
    while ((n = fread(buf, 1, sizeof(buf), f)) > 0)
        sb_append_n(&held, buf, n);
    fclose(f);
    char *kept = xasprintf("%s/%s.o", obj_dir,
                           project_sha256_hex(held.data, held.len));
    free(held.data);
    return rename(obj, kept) == 0 ? kept : obj;
}

typedef struct {
    char *name;
    int bytes;
} FrameDiag;

/* clang:  ... stack frame size (4200) exceeds limit (1500) in function 'f'
 *         (in 'f' without "function" when it is not the linker reporting)
 * gcc:    file.c: In function 'f':
 *         file.c:9:1: warning: the frame size of 1040 bytes is larger than 800 bytes
 * Returns how many were found. */
static int parse_frame_diags(const char *text, FrameDiag **out) {
    int n = 0, cap = 0;
    FrameDiag *v = NULL;
    char gcc_fn[256] = "";
    const char *p = text;
    while (*p) {
        const char *eol = strchr(p, '\n');
        size_t len = eol ? (size_t)(eol - p) : strlen(p);
        char *line = (char *)xmalloc(len + 1);
        memcpy(line, p, len);
        line[len] = '\0';
        const char *q;
        if ((q = strstr(line, "In function '")) != NULL) {
            q += strlen("In function '");
            const char *e = strchr(q, '\'');
            if (e && (size_t)(e - q) < sizeof(gcc_fn)) {
                memcpy(gcc_fn, q, (size_t)(e - q));
                gcc_fn[e - q] = '\0';
            }
        } else {
            int bytes = 0;
            char name[256] = "";
            if ((q = strstr(line, "stack frame size (")) != NULL) {
                bytes = atoi(q + strlen("stack frame size ("));
                const char *in = strstr(q, ") in ");
                if (in) {
                    in += strlen(") in ");
                    if (!strncmp(in, "function ", 9))
                        in += 9;
                    if (*in == '\'') {
                        in++;
                        const char *e = strchr(in, '\'');
                        if (e && (size_t)(e - in) < sizeof(name)) {
                            memcpy(name, in, (size_t)(e - in));
                            name[e - in] = '\0';
                        }
                    }
                }
            } else if ((q = strstr(line, "the frame size of ")) != NULL) {
                bytes = atoi(q + strlen("the frame size of "));
                snprintf(name, sizeof(name), "%s", gcc_fn);
            }
            if (bytes > 0 && name[0]) {
                if (n == cap) {
                    cap = cap ? cap * 2 : 8;
                    v = (FrameDiag *)xrealloc(v, sizeof(FrameDiag) * (size_t)cap);
                }
                v[n].name = xstrdup(name);
                v[n].bytes = bytes;
                n++;
            }
        }
        free(line);
        if (!eol)
            break;
        p = eol + 1;
    }
    *out = v;
    return n;
}

/* The compiler's own output with the frame diagnostics removed: every other
 * warning still reaches the user exactly as before.
 *
 * clang ends a compile that warned with "N warning(s) generated.", and that
 * count includes the frame reports. Under LTO they come from the linker,
 * which prints no such line, but a development build (-O0, no LTO) reports
 * frames at compile time, and every dev build of a program with a guarded
 * function printed "1 warning generated." and nothing else. The count is
 * reduced by the reports removed, and the line goes when none are left. */
static char *strip_frame_diags(const char *text) {
    StrBuf keep;
    sb_init(&keep);
    const char *p = text;
    char *held = NULL; /* an "In function" line waiting to learn what follows */
    int in_diag = 0;   /* inside a frame diagnostic's source/caret lines */
    int dropped = 0;   /* frame reports since the last summary line */
    while (*p) {
        const char *eol = strchr(p, '\n');
        size_t len = eol ? (size_t)(eol - p) : strlen(p);
        char *line = (char *)xmalloc(len + 2);
        memcpy(line, p, len);
        line[len] = '\n';
        line[len + 1] = '\0';
        int is_frame = strstr(line, "stack frame size (") ||
                       strstr(line, "the frame size of ");
        int is_ctx = strstr(line, "In function '") != NULL;
        int is_top = strstr(line, ": At top level:") != NULL;
        /* What follows a frame report up to the next diagnostic is its
         * source and caret lines: "  9 | ..." on clang 17 and gcc, but the
         * bare source line on clang 15, which matching on '|' let through
         * (Xcode 15 dev builds printed the function's signature and a
         * caret). */
        int is_diag = strstr(line, ": warning: ") || strstr(line, ": error: ") ||
                      strstr(line, ": note: ") || !strncmp(line, "warning: ", 9) ||
                      !strncmp(line, "error: ", 7) ||
                      strstr(line, "In file included from ");
        int total = 0;
        char tail[32] = "";
        int is_summary = sscanf(line, "%d warning%31[^\n]", &total, tail) == 2 &&
                         (!strcmp(tail, " generated.") ||
                          !strcmp(tail, "s generated."));
        int is_snippet = in_diag && !is_frame && !is_diag && !is_ctx &&
                         !is_top && !is_summary;
        if (is_frame) {
            free(held);
            held = NULL;
            in_diag = 1;
            dropped++;
        } else if (is_summary && dropped > 0) {
            int left = total - dropped;
            dropped = 0;
            in_diag = 0;
            if (left > 0)
                sb_append(&keep, xasprintf("%d warning%s generated.\n", left,
                                           left == 1 ? "" : "s"));
        } else if (is_snippet) {
            /* source or caret line of a frame diagnostic: dropped */
        } else if (is_ctx) {
            free(held);
            held = line;
            line = NULL;
            in_diag = 0;
        } else {
            if (held) {
                sb_append(&keep, held);
                free(held);
                held = NULL;
            }
            in_diag = 0;
            sb_append(&keep, line);
        }
        free(line);
        if (!eol)
            break;
        p = eol + 1;
    }
    if (held) {
        sb_append(&keep, held);
        free(held);
    }
    return keep.data ? keep.data : xstrdup("");
}

/* True if `name` is the C name of a function this build emitted that can take
 * a guard: a slang function or a generated codec (codegen_function_symbols).
 * A guarded function's body is reported as NAME__body. `*base` gets the
 * function's own name.
 *
 * gcc reports a function it cloned under the clone's name -- NAME.constprop,
 * NAME.isra.0, NAME.part.0, NAME.lto_priv.0 -- and a clone's frame is the
 * function's. Matched only on the exact name, those were never guarded on
 * Linux: tests/json_wide's 3 KB decoder came back as
 * 'sl_jdf_json_wide_Wide.constprop' and overflowed its task stack. A C
 * identifier has no '.', so everything from the first one is the suffix. */
static int is_slang_symbol(const char *name, char *base, size_t cap) {
    snprintf(base, cap, "%s", name);
    char *dot = strchr(base, '.');
    if (dot)
        *dot = '\0';
    size_t l = strlen(base);
    if (l > 6 && !strcmp(base + l - 6, "__body"))
        base[l - 6] = '\0';
    int n = 0;
    const char *const *syms = codegen_function_symbols(&n);
    for (int i = 0; i < n; i++)
        if (!strcmp(syms[i], base))
            return 1;
    return 0;
}

/* A guard reserves its frame rounded up to this (sl_rt_frame_probe's page,
 * runtime/sl_core.c), so a frame is recorded rounded up the same way: growth
 * that stays inside the page changes nothing the guard does, and must not
 * cost a compile. It used to: guarding a function grew its frame by a few
 * bytes (1848 -> 1864), that counted as a change, and the whole program was
 * compiled a third time for nothing -- two thirds of a large program's build
 * (say: 3 compiles, 225 s; 79 s with no guards at all). */
#define FRAME_GUARD_ROUND 4096
#define FRAME_CACHE_MAX_BYTES (1 << 24)
#define FRAME_CACHE_MAX_ENTRIES 65536
#define FRAME_CACHE_HEADER "slang-frames 1"

static int frame_round(int bytes) {
    return ((bytes + FRAME_GUARD_ROUND - 1) / FRAME_GUARD_ROUND) *
           FRAME_GUARD_ROUND;
}

/* ---- the frame guard cache ----
 *
 * The guards a build ended with, kept for the next build of the same program
 * (~/.cache/slang/frames/, keyed by the entry file's real path and the frame
 * limit) and applied before its first compile. A rebuild after an edit then
 * compiles once, where it compiled once to rediscover the same guards and
 * again to apply them. Nothing depends on the cache being right: every
 * compile still reports every frame over the limit, and one bigger than its
 * recorded guard is regenerated and compiled again, as before. A guard on a
 * function that has shrunk only reserves stack, and the next save drops it.
 * Builds that write C only (--emit-c) neither read nor write it. */
typedef struct {
    char **syms;
    int *frames;
    int n;
} FrameSet;

static void frame_set_put(FrameSet *fs, const char *sym, int frame) {
    for (int i = 0; i < fs->n; i++)
        if (!strcmp(fs->syms[i], sym)) {
            if (frame > fs->frames[i])
                fs->frames[i] = frame;
            return;
        }
    fs->syms = (char **)xrealloc(fs->syms, sizeof(char *) * (size_t)(fs->n + 1));
    fs->frames = (int *)xrealloc(fs->frames, sizeof(int) * (size_t)(fs->n + 1));
    fs->syms[fs->n] = xstrdup(sym);
    fs->frames[fs->n] = frame;
    fs->n++;
}

/* A C identifier no longer than parse_frame_diags keeps: anything else in
 * the file is not ours, and is ignored rather than trusted. */
static int frame_sym_ok(const char *s) {
    size_t n = strlen(s);
    if (n == 0 || n > 255)
        return 0;
    for (size_t i = 0; i < n; i++)
        if (!isalnum((unsigned char)s[i]) && s[i] != '_')
            return 0;
    return 1;
}

/* NULL when there is no cache to use: no HOME or SLANG_CACHE, or an entry
 * whose real path cannot be had. */
static char *frame_cache_path(const char *input) {
    char real[PATH_MAX];
    if (!realpath(input, real))
        return NULL;
    char *dir = project_cache_subdir("frames");
    if (!dir)
        return NULL;
    /* A dev build's frames are -O0's: a separate set of guards. */
    /* A test runner is written to a new temporary directory every run,
     * so its own path never matched twice and every `slangc test` of a
     * program with a large frame compiled it twice -- zokor's full runner,
     * twice over 400 s each on linux-arm64. It is keyed by what it tests
     * instead: the package directory and the --run filter, since a
     * filtered runner is a different program whose save would otherwise
     * replace the full runner's guards. */
    const char *mode = race_build ? "race" : asan_build ? "asan"
                       : dev_build ? "dev" : "release";
    const char *tgt = target_triple ? target_triple : "host";
    const char *lnk = static_build ? "static" : "dynamic";
    char *key = frame_cache_test_key
                    ? xasprintf("test\n%s\n%d\n%s\n%s\n%s",
                                frame_cache_test_key, frame_limit(), mode, tgt,
                                lnk)
                    : xasprintf("%s\n%d\n%s\n%s\n%s", real, frame_limit(),
                                mode, tgt, lnk);
    unsigned long long h = 1469598103934665603ULL; /* FNV-1a */
    for (const char *p = key; *p; p++) {
        h ^= (unsigned char)*p;
        h *= 1099511628211ULL;
    }
    free(key);
    return xasprintf("%s/%016llx", dir, h);
}

static void frame_cache_load(const char *path, FrameSet *fs) {
    FILE *f = fopen(path, "r");
    if (!f)
        return;
    char line[512];
    if (!fgets(line, sizeof(line), f) ||
        strcmp(line, FRAME_CACHE_HEADER "\n")) {
        fclose(f);
        return;
    }
    while (fs->n < FRAME_CACHE_MAX_ENTRIES && fgets(line, sizeof(line), f)) {
        int bytes = 0;
        char sym[256];
        if (sscanf(line, "%d %255s", &bytes, sym) != 2)
            continue;
        if (bytes <= 0 || bytes > FRAME_CACHE_MAX_BYTES || !frame_sym_ok(sym))
            continue;
        frame_set_put(fs, sym, frame_round(bytes));
    }
    fclose(f);
}

static void frame_cache_write(const char *path, const char *const *syms,
                              const int *frames, int n) {
    char *tmp = xasprintf("%s.%ld.tmp", path, (long)getpid());
    FILE *f = fopen(tmp, "w");
    if (!f) {
        free(tmp);
        return;
    }
    int bad = fputs(FRAME_CACHE_HEADER "\n", f) < 0;
    for (int i = 0; i < n && !bad; i++)
        bad = fprintf(f, "%d %s\n", frames[i], syms[i]) < 0;
    if (fclose(f) != 0 || bad || rename(tmp, path) != 0)
        remove(tmp);
    free(tmp);
}

/* The slang functions the last compile reported over the limit: what the
 * next build should start out guarding. Written whole to a temporary file
 * and renamed over the old one, so a concurrent build of the same program
 * reads one whole file or the other. Failure costs only a compile. */
static void frame_cache_save(const char *path, const char *cc_out) {
    FrameDiag *diags = NULL;
    int nd = parse_frame_diags(cc_out, &diags);
    FrameSet fs = {0};
    for (int i = 0; i < nd; i++) {
        char base[256];
        if (is_slang_symbol(diags[i].name, base, sizeof(base)) &&
            frame_sym_ok(base))
            frame_set_put(&fs, base, frame_round(diags[i].bytes));
    }
    frame_cache_write(path, (const char *const *)fs.syms, fs.frames, fs.n);
}

static int apply_frame_diags(const char *cc_out, const char ***guard_syms,
                             int **guard_frames, int *nguard) {
    FrameDiag *diags = NULL;
    int nd = parse_frame_diags(cc_out, &diags);
    int changed = 0;
    for (int i = 0; i < nd; i++) {
        char base[256];
        if (!is_slang_symbol(diags[i].name, base, sizeof(base)))
            continue;
        int at = -1;
        for (int k = 0; k < *nguard; k++) {
            if (!strcmp((*guard_syms)[k], base)) {
                at = k;
                break;
            }
        }
        if (at < 0) {
            *guard_syms = (const char **)xrealloc(
                *guard_syms, sizeof(char *) * (size_t)(*nguard + 1));
            *guard_frames = (int *)xrealloc(
                *guard_frames, sizeof(int) * (size_t)(*nguard + 1));
            (*guard_syms)[*nguard] = xstrdup(base);
            (*guard_frames)[*nguard] = frame_round(diags[i].bytes);
            (*nguard)++;
            changed = 1;
        } else if (diags[i].bytes > (*guard_frames)[at]) {
            (*guard_frames)[at] = frame_round(diags[i].bytes);
            changed = 1;
        }
    }
    return changed;
}

typedef struct {
    int unit_idx;
    char *cmd;
    char *tmp_c;
    char *tmp_o;
    char *obj_path;
    char *err_path;
    char *err_text;
    int exit_status;
} UnitJob;

static void write_dev_units_dump(const char *path, const DevUnits *du) {
    FILE *f = fopen(path, "wb");
    if (!f)
        return;
    if (du->common_h.len)
        fwrite(du->common_h.data, 1, du->common_h.len, f);
    for (int i = 0; i < du->nunits; i++) {
        if (du->units[i].len)
            fwrite(du->units[i].data, 1, du->units[i].len, f);
    }
    fclose(f);
}

static int canonical_out_path(const char *path, char *out, size_t n) {
    if (realpath(path, out))
        return 1;
    const char *slash = strrchr(path, '/');
    char dir[PATH_MAX];
    const char *base;
    if (!slash) {
        if (!getcwd(dir, sizeof(dir)))
            return 0;
        base = path;
    } else if (slash == path) {
        snprintf(dir, sizeof(dir), "/");
        base = slash + 1;
    } else {
        size_t dlen = (size_t)(slash - path);
        if (dlen >= sizeof(dir))
            return 0;
        char raw_dir[PATH_MAX];
        memcpy(raw_dir, path, dlen);
        raw_dir[dlen] = '\0';
        if (!realpath(raw_dir, dir))
            return 0;
        base = slash + 1;
    }
    int r = !strcmp(dir, "/")
                ? snprintf(out, n, "/%s", base)
                : snprintf(out, n, "%s/%s", dir, base);
    return r > 0 && (size_t)r < n;
}

static char *link_stamp_path(const char *link_dir, const char *outname) {
    if (!link_dir)
        return NULL;
    char abs[PATH_MAX];
    if (!canonical_out_path(outname, abs, sizeof(abs)))
        return NULL;
    char *hex = project_sha256_hex(abs, strlen(abs));
    char *p = xasprintf("%s/%s", link_dir, hex);
    free(hex);
    return p;
}

static int link_stamp_matches(const char *stamp_path, const char *link_hex,
                              const char *outname) {
    if (!stamp_path)
        return 0;
    FILE *f = fopen(stamp_path, "r");
    if (!f)
        return 0;
    char shex[128] = "";
    long long ssz = -1, smtime = -1;
    int ok = fscanf(f, "%127s %lld %lld", shex, &ssz, &smtime) == 3;
    fclose(f);
    if (!ok || strcmp(shex, link_hex) != 0)
        return 0;
    struct stat st;
    if (stat(outname, &st) != 0)
        return 0;
    return (long long)st.st_size == ssz && (long long)st.st_mtime == smtime;
}

static void link_stamp_save(const char *stamp_path, const char *link_hex,
                            const char *outname) {
    if (!stamp_path)
        return;
    struct stat st;
    if (stat(outname, &st) != 0)
        return;
    char *tmp = xasprintf("%s.%ld.tmp", stamp_path, (long)getpid());
    FILE *f = fopen(tmp, "w");
    if (!f) {
        free(tmp);
        return;
    }
    int bad = fprintf(f, "%s\n%lld\n%lld\n", link_hex, (long long)st.st_size,
                      (long long)st.st_mtime) < 0;
    if (fclose(f) != 0 || bad || rename(tmp, stamp_path) != 0)
        remove(tmp);
    free(tmp);
}

static int detect_pch_kind(const char *cc_cmd) {
    char *vcmd = xasprintf("%s --version", cc_cmd);
    char *vout = NULL;
    int rc = run_capture(vcmd, &vout);
    free(vcmd);
    int is_clang = (rc == 0 && vout && strstr(vout, "clang") != NULL);
    free(vout);
    return is_clang;
}

static int write_atomic(const char *path, const char *data, size_t len) {
    char *tmp = xasprintf("%s.%ld.tmp", path, (long)getpid());
    FILE *f = fopen(tmp, "wb");
    if (!f || (len && fwrite(data, 1, len, f) != len) || fclose(f) != 0 ||
        rename(tmp, path) != 0) {
        if (f)
            fclose(f);
        remove(tmp);
        free(tmp);
        return 0;
    }
    free(tmp);
    return 1;
}

static int prepare_dev_pch(const char *pch_dir, const char *cc_cmd,
                           const char *ucflags, const StrBuf *common_h,
                           const char *common_hex, const char **mode_out,
                           char **pch_arg_out, StrBuf *diags_out) {
    *mode_out = "inline";
    *pch_arg_out = NULL;
    if (!pch_dir)
        return 0;

    StrBuf phb;
    sb_init(&phb);
    sb_reserve(&phb, strlen(cc_cmd) + strlen(ucflags) + strlen(common_hex) + 24);
    sb_append(&phb, "pch-v1");
    sb_append_n(&phb, "\0", 1);
    sb_append(&phb, cc_cmd);
    sb_append_n(&phb, "\0", 1);
    sb_append(&phb, ucflags);
    sb_append_n(&phb, "\0", 1);
    sb_append(&phb, common_hex);
    char *pch_hex = project_sha256_hex(phb.data, phb.len);
    free(phb.data);

    char *hdr_path = xasprintf("%s/%s.h", pch_dir, pch_hex);
    char *kind_path = xasprintf("%s/%s.kind", pch_dir, pch_hex);
    char *clang_pch = xasprintf("%s/%s.pch", pch_dir, pch_hex);
    char *gcc_pch = xasprintf("%s/%s.h.gch", pch_dir, pch_hex);

    if (exists(kind_path) && exists(hdr_path)) {
        char *ktxt = read_text_file(kind_path);
        if (!strncmp(ktxt, "clang", 5) && exists(clang_pch)) {
            utimes(clang_pch, NULL);
            utimes(kind_path, NULL);
            free(ktxt);
            free(gcc_pch);
            free(kind_path);
            free(hdr_path);
            free(pch_hex);
            *mode_out = "pch-clang";
            *pch_arg_out = clang_pch;
            return 1;
        }
        if (!strncmp(ktxt, "gcc", 3) && exists(gcc_pch)) {
            utimes(gcc_pch, NULL);
            utimes(kind_path, NULL);
            free(ktxt);
            free(clang_pch);
            free(gcc_pch);
            free(kind_path);
            free(pch_hex);
            *mode_out = "pch-gcc";
            *pch_arg_out = hdr_path;
            return 1;
        }
        free(ktxt);
    }

    int is_clang = detect_pch_kind(cc_cmd);
    if (!exists(hdr_path) &&
        !write_atomic(hdr_path, common_h->data, common_h->len) &&
        !exists(hdr_path)) {
        free(clang_pch);
        free(gcc_pch);
        free(kind_path);
        free(hdr_path);
        free(pch_hex);
        return 0;
    }

    const char *pch_out = is_clang ? clang_pch : gcc_pch;
    char *pch_tmp =
        xasprintf("%s/%s.%ld.%s", pch_dir, pch_hex, (long)getpid(),
                  is_clang ? "pch" : "gch");
    char *pcmd = xasprintf("%s %s -x c-header %s -c -o %s", cc_cmd, ucflags,
                           hdr_path, pch_tmp);
    char *pout = NULL;
    int pst = run_capture(pcmd, &pout);
    free(pcmd);
    if (pst != 0) {
        remove(pch_tmp);
        remove(kind_path);
        free(pout);
        free(pch_tmp);
        free(clang_pch);
        free(gcc_pch);
        free(kind_path);
        free(hdr_path);
        free(pch_hex);
        return 0;
    }
    if (pout && pout[0])
        sb_append(diags_out, pout);
    free(pout);

    if (rename(pch_tmp, pch_out) != 0) {
        remove(pch_tmp);
        if (!exists(pch_out)) {
            remove(kind_path);
            free(pch_tmp);
            free(clang_pch);
            free(gcc_pch);
            free(kind_path);
            free(hdr_path);
            free(pch_hex);
            return 0;
        }
    }
    free(pch_tmp);

    const char *kstr = is_clang ? "clang\n" : "gcc\n";
    if (!write_atomic(kind_path, kstr, strlen(kstr))) {
        remove(kind_path);
        free(clang_pch);
        free(gcc_pch);
        free(kind_path);
        free(hdr_path);
        free(pch_hex);
        return 0;
    }
    free(kind_path);
    free(pch_hex);
    if (is_clang) {
        free(gcc_pch);
        free(hdr_path);
        *mode_out = "pch-clang";
        *pch_arg_out = clang_pch;
    } else {
        free(clang_pch);
        free(gcc_pch);
        *mode_out = "pch-gcc";
        *pch_arg_out = hdr_path;
    }
    return 1;
}

static int compile_dev_units_parallel(const DevUnits *du, const char *obj_dir,
                                      const char *pch_dir,
                                      const char *cc_cmd, const char *ucflags,
                                      int can_retry, const char ***guard_syms,
                                      int **guard_frames, int *nguard,
                                      char **obj_paths, int *obj_is_tmp,
                                      int *any_hit_out, int *changed_out,
                                      StrBuf *diags_out) {
    int n = du->nunits;
    UnitJob *jobs = (UnitJob *)xmalloc(sizeof(UnitJob) * (size_t)n);
    memset(jobs, 0, sizeof(UnitJob) * (size_t)n);
    int nmiss = 0;
    *any_hit_out = 0;
    *changed_out = 0;
    size_t ucflags_len = strlen(ucflags);
    size_t cc_len = strlen(cc_cmd);
    char *common_hex =
        project_sha256_hex(du->common_h.data, du->common_h.len);
    const char *mode = "inline";
    char *pch_arg = NULL;
    prepare_dev_pch(pch_dir, cc_cmd, ucflags, &du->common_h, common_hex, &mode,
                    &pch_arg, diags_out);
    size_t mode_len = strlen(mode);
    size_t chex_len = strlen(common_hex);

    for (int u = 0; u < n; u++) {
        SlSha256 hs;
        project_sha256_init(&hs);
        project_sha256_update(&hs, "obj-v2", 7);
        project_sha256_update(&hs, cc_cmd, cc_len + 1);
        project_sha256_update(&hs, ucflags, ucflags_len + 1);
        project_sha256_update(&hs, mode, mode_len + 1);
        project_sha256_update(&hs, common_hex, chex_len + 1);
        project_sha256_update(&hs, du->units[u].data, du->units[u].len);
        char *hex = project_sha256_final_hex(&hs);

        char *obj_path = xasprintf("%s/%s.o", obj_dir, hex);
        if (exists(obj_path)) {
            free(hex);
            utimes(obj_path, NULL);
            *any_hit_out = 1;
            obj_paths[u] = obj_path;
            obj_is_tmp[u] = 0;
            continue;
        }
        UnitJob *jb = &jobs[nmiss++];
        jb->unit_idx = u;
        jb->obj_path = obj_path;
        jb->tmp_c = xasprintf("%s/%s.%ld.%d.c", obj_dir, hex, (long)getpid(), u);
        jb->tmp_o = xasprintf("%s/%s.%ld.%d.o", obj_dir, hex, (long)getpid(), u);
        jb->err_path =
            xasprintf("%s/%s.%ld.%d.err", obj_dir, hex, (long)getpid(), u);
        free(hex);
        if (!strcmp(mode, "pch-clang")) {
            write_file(jb->tmp_c, du->units[u].data, du->units[u].len);
            jb->cmd = xasprintf("%s %s -include-pch %s -c %s -o %s", cc_cmd,
                                ucflags, pch_arg, jb->tmp_c, jb->tmp_o);
        } else if (!strcmp(mode, "pch-gcc")) {
            write_file(jb->tmp_c, du->units[u].data, du->units[u].len);
            jb->cmd = xasprintf("%s %s -include %s -c %s -o %s", cc_cmd,
                                ucflags, pch_arg, jb->tmp_c, jb->tmp_o);
        } else {
            write_two_parts(jb->tmp_c, du->common_h.data, du->common_h.len,
                            du->units[u].data, du->units[u].len);
            jb->cmd = xasprintf("%s %s -c %s -o %s", cc_cmd, ucflags,
                                jb->tmp_c, jb->tmp_o);
        }
    }

    free(pch_arg);
    free(common_hex);
    if (nmiss > 0) {
        long ncpu = sysconf(_SC_NPROCESSORS_ONLN);
        int max_jobs = ncpu > 0 ? (int)ncpu : 4;
        if (max_jobs > 16)
            max_jobs = 16;
        int active = 0;
        pid_t *pids = (pid_t *)xmalloc(sizeof(pid_t) * (size_t)nmiss);
        for (int j = 0; j < nmiss; j++) {
            while (active >= max_jobs) {
                int wst = 0;
                pid_t done = waitpid(-1, &wst, 0);
                if (done < 0 && errno == EINTR)
                    continue;
                if (done <= 0)
                    break;
                for (int k = 0; k < j; k++) {
                    if (pids[k] == done) {
                        jobs[k].exit_status = wst;
                        pids[k] = -1;
                        active--;
                        break;
                    }
                }
            }
            pid_t p = fork();
            if (p == 0) {
                setenv("LC_ALL", "C", 1);
                int efd = open(jobs[j].err_path,
                               O_WRONLY | O_CREAT | O_TRUNC, 0644);
                if (efd >= 0) {
                    dup2(efd, STDOUT_FILENO);
                    dup2(efd, STDERR_FILENO);
                    close(efd);
                }
                execl("/bin/sh", "sh", "-c", jobs[j].cmd, (char *)NULL);
                _exit(127);
            }
            if (p < 0) {
                jobs[j].exit_status =
                    run_capture(jobs[j].cmd, &jobs[j].err_text);
                pids[j] = -1;
            } else {
                pids[j] = p;
                active++;
            }
        }
        while (active > 0) {
            int wst = 0;
            pid_t done = waitpid(-1, &wst, 0);
            if (done < 0 && errno == EINTR)
                continue;
            if (done <= 0)
                break;
            for (int k = 0; k < nmiss; k++) {
                if (pids[k] == done) {
                    jobs[k].exit_status = wst;
                    pids[k] = -1;
                    active--;
                    break;
                }
            }
        }
        free(pids);
    }

    int failed = 0;
    for (int j = 0; j < nmiss; j++) {
        if (!jobs[j].err_text)
            jobs[j].err_text = read_text_file(jobs[j].err_path);
        remove(jobs[j].err_path);
        remove(jobs[j].tmp_c);
        if (jobs[j].exit_status != 0)
            failed = 1;
    }

    if (failed) {
        for (int j = 0; j < nmiss; j++) {
            if (jobs[j].err_text && jobs[j].err_text[0])
                sb_append(diags_out, jobs[j].err_text);
            remove(jobs[j].tmp_o);
            free(jobs[j].err_text);
            free(jobs[j].cmd);
            free(jobs[j].tmp_c);
            free(jobs[j].tmp_o);
            free(jobs[j].obj_path);
            free(jobs[j].err_path);
        }
        free(jobs);
        return -1;
    }

    for (int j = 0; j < nmiss; j++) {
        int u = jobs[j].unit_idx;
        int dirty = apply_frame_diags(jobs[j].err_text, guard_syms,
                                      guard_frames, nguard);
        if (dirty)
            *changed_out = 1;
        if (jobs[j].err_text && jobs[j].err_text[0])
            sb_append(diags_out, jobs[j].err_text);
        if (dirty && can_retry) {
            /* Do not cache an unguarded unit `.o` when a guarded retry runs. */
            remove(jobs[j].tmp_o);
            free(jobs[j].obj_path);
            free(jobs[j].tmp_o);
            obj_paths[u] = NULL;
            obj_is_tmp[u] = 0;
        } else if (dirty) {
            obj_paths[u] = jobs[j].tmp_o;
            obj_is_tmp[u] = 1;
            free(jobs[j].obj_path);
        } else {
            if (rename(jobs[j].tmp_o, jobs[j].obj_path) != 0) {
                if (exists(jobs[j].obj_path)) {
                    remove(jobs[j].tmp_o);
                    free(jobs[j].tmp_o);
                    obj_paths[u] = jobs[j].obj_path;
                    obj_is_tmp[u] = 0;
                } else {
                    free(jobs[j].obj_path);
                    obj_paths[u] = jobs[j].tmp_o;
                    obj_is_tmp[u] = 1;
                }
            } else {
                free(jobs[j].tmp_o);
                obj_paths[u] = jobs[j].obj_path;
                obj_is_tmp[u] = 0;
            }
        }
        free(jobs[j].err_text);
        free(jobs[j].cmd);
        free(jobs[j].tmp_c);
        free(jobs[j].err_path);
    }
    free(jobs);
    return 0;
}

static int is_cache_temp_name(const char *name) {
    size_t len = strlen(name);
    if ((len > 4 && !strcmp(name + len - 4, ".tmp")) ||
        (len > 2 && !strcmp(name + len - 2, ".c")) ||
        (len > 4 && !strcmp(name + len - 4, ".err")))
        return 1;
    const char *dot = strchr(name, '.');
    while (dot) {
        const char *p = dot + 1;
        if (isdigit((unsigned char)*p)) {
            while (isdigit((unsigned char)*p))
                p++;
            if (*p == '.')
                return 1;
        }
        dot = strchr(dot + 1, '.');
    }
    return 0;
}

static void prune_cache_subdir(const char *dir, int is_pch, time_t now) {
    DIR *d = opendir(dir);
    if (!d)
        return;
    struct dirent *ent;
    while ((ent = readdir(d)) != NULL) {
        const char *name = ent->d_name;
        if (name[0] == '.')
            continue;
        char *path = xasprintf("%s/%s", dir, name);
        struct stat st;
        if (lstat(path, &st) == 0 && S_ISREG(st.st_mode)) {
            double age = difftime(now, st.st_mtime);
            if (is_cache_temp_name(name)) {
                if (age > 86400.0)
                    unlink(path);
            } else if (age > 14.0 * 86400.0) {
                int keep_hdr = 0;
                if (is_pch) {
                    size_t nlen = strlen(name);
                    if (nlen > 2 && !strcmp(name + nlen - 2, ".h")) {
                        char *stem = xasprintf("%.*s", (int)(nlen - 2), name);
                        char *p1 = xasprintf("%s/%s.pch", dir, stem);
                        char *p2 = xasprintf("%s/%s.h.gch", dir, stem);
                        struct stat pst;
                        if ((lstat(p1, &pst) == 0 && S_ISREG(pst.st_mode) &&
                             difftime(now, pst.st_mtime) <= 14.0 * 86400.0) ||
                            (lstat(p2, &pst) == 0 && S_ISREG(pst.st_mode) &&
                             difftime(now, pst.st_mtime) <= 14.0 * 86400.0))
                            keep_hdr = 1;
                        free(stem);
                        free(p1);
                        free(p2);
                    }
                }
                if (!keep_hdr)
                    unlink(path);
            }
        }
        free(path);
    }
    closedir(d);
}

static void prune_dev_cache(const char *obj_dir) {
    if (!obj_dir)
        return;
    size_t len = strlen(obj_dir);
    if (len < 4 || strcmp(obj_dir + len - 4, "/obj") != 0)
        return;
    char *root = xasprintf("%.*s", (int)(len - 4), obj_dir);
    char *stamp = xasprintf("%s/.prune-stamp", root);
    time_t now = time(NULL);
    struct stat sst;
    if (lstat(stamp, &sst) == 0 && S_ISREG(sst.st_mode) &&
        difftime(now, sst.st_mtime) < 86400.0) {
        free(stamp);
        free(root);
        return;
    }
    int fd = open(stamp, O_WRONLY | O_CREAT, 0644);
    if (fd >= 0) {
        close(fd);
        utimes(stamp, NULL);
    }
    static const char *subs[] = {"obj", "rt", "pch", "link"};
    for (size_t i = 0; i < sizeof(subs) / sizeof(subs[0]); i++) {
        char *sub = xasprintf("%s/%s", root, subs[i]);
        prune_cache_subdir(sub, !strcmp(subs[i], "pch"), now);
        free(sub);
    }
    free(stamp);
    free(root);
}

/* The files a library build writes, from its -o name: libfoo gives
 * libfoo.so (or .dylib, .a) and foo.h, whose functions foo_free and foo_stop
 * are named after it. */
static const char *lib_paths(const char *outname, const char *input,
                             char **header) {
    const char *base = strrchr(outname, '/');
    base = base ? base + 1 : outname;
    char *dir = xstrdup(outname);
    dir[base - outname] = '\0';
    char *name = xstrdup(strncmp(base, "lib", 3) || !base[3] ? base : base + 3);
    (void)input;
    *header = xasprintf("%s%s.h", dir, name);
    return xasprintf("%slib%s.%s", dir, name,
                     lib_kind == LIB_STATIC            ? "a"
                     : target_is_darwin(target_triple) ? "dylib"
                                                       : "so");
}

/* The name in C: letters, digits and _. */
static char *lib_c_name(const char *outname, const char *input) {
    char *header;
    lib_paths(outname ? outname : derive_stem(input), input, &header);
    char *slash = strrchr(header, '/');
    char *n = xstrdup(slash ? slash + 1 : header);
    n[strlen(n) - 2] = '\0'; /* .h */
    for (char *p = n; *p; p++)
        if (!isalnum((unsigned char)*p))
            *p = '_';
    return isdigit((unsigned char)n[0]) ? xasprintf("_%s", n) : n;
}

static char *lib_link_flags(const char *outname) {
    const char *base = strrchr(outname, '/');
    base = base ? base + 1 : outname;
    /* one object of everything: linked again, hidden names become local to
       it (archive_lib) */
    if (lib_kind == LIB_STATIC)
        return xasprintf(LIB_CFLAGS "-r -nostdlib ");
    if (target_is_darwin(target_triple))
        return xasprintf(LIB_CFLAGS "-dynamiclib -Wl,-install_name,@rpath/%s ",
                         base);
    /* nodelete: its threads outlive a dlclose. defs: a missing C function is
       an error here, not when the library is loaded (the sanitizers' own
       are found then). */
    return xasprintf(LIB_CFLAGS "-shared -Wl,-soname,%s -Wl,-z,nodelete %s",
                     base, race_build || asan_build ? "" : "-Wl,-z,defs ");
}

static int archive_lib(const char *obj, const char *out) {
    char *said;
    char *cmd;
    if (!target_is_darwin(target_triple)) {
        cmd = xasprintf("objcopy --localize-hidden '%s'", obj);
        if (run_capture(cmd, &said) != 0) {
            fprintf(stderr, "slang: objcopy failed (it comes with binutils): "
                            "%s\n", said);
            remove(obj);
            return 0;
        }
    }
    remove(out);
    cmd = xasprintf("ar rcs '%s' '%s'", out, obj);
    int st = run_capture(cmd, &said);
    remove(obj);
    if (st != 0)
        fprintf(stderr, "slang: ar failed: %s\n", said);
    return st == 0;
}

static int build(const char *input, const char *outname, int emit_c,
                 int keep_c, int run, int want_mir_dump) {
    if (lib_kind)
        codegen_set_lib(lib_c_name(outname, input));
    /* ---- frontend: load the main package and all imports ---- */
    PkgList pkgs;
    int main_index = load_packages(input, &pkgs);

    if (want_mir_dump) {
        dump_mir(pkgs.items, pkgs.count, main_index, stdout);
        return 0;
    }

    /* Last build's guards, before the first codegen: see frame_cache_path. */
    char *frame_cache = emit_c ? NULL : frame_cache_path(input);
    FrameSet cached = {0};
    if (frame_cache)
        frame_cache_load(frame_cache, &cached);
    if (cached.n)
        codegen_set_frame_guards((const char *const *)cached.syms,
                                 cached.frames, cached.n);

    StrBuf out;
    sb_init(&out);
    StrBuf rt_out;
    sb_init(&rt_out);
    DevUnits du = {0};
    int want_tls = 0;
    int want_dns = 0;
    int want_crypto = 0;
    int want_sql = 0;
    int want_compress = 0;
    int want_fswatch = 0;
    char *rt_dir = NULL;
    char *obj_dir = NULL;
    char *link_dir = NULL;
    char *pch_dir = NULL;
    int use_rt_cache = dev_build && !lib_kind && !emit_c && !keep_c &&
                       !race_build &&
                       !static_build && !target_triple &&
                       (!sysroot_dir || !*sysroot_dir) &&
                       !getenv("SLANG_NO_RT_CACHE");
    if (use_rt_cache) {
        rt_dir = project_cache_subdir("rt");
        obj_dir = project_cache_subdir("obj");
        if (!rt_dir || !obj_dir) {
            free(rt_dir);
            free(obj_dir);
            rt_dir = NULL;
            obj_dir = NULL;
            use_rt_cache = 0;
        } else {
            link_dir = project_cache_subdir("link");
            pch_dir = project_cache_subdir("pch");
        }
    }
    for (int i = 0; i < pkgs.count; i++)
        if (pkgs.items[i].prog->nincludes) {
            static char header_cc[PATH_MAX];
            if (!resolve_cc(header_cc, sizeof(header_cc)))
                return 1;
            cheader_cc = header_cc;
            break;
        }

    if (use_rt_cache) {
        codegen_program_dev_units(pkgs.items, pkgs.count, main_index, &rt_out,
                                  &du, &want_tls, &want_dns, &want_crypto,
                                  &want_sql, &want_compress, &want_fswatch);
    } else {
        codegen_program(pkgs.items, pkgs.count, main_index, &out, &want_tls,
                        &want_dns, &want_crypto, &want_sql, &want_compress,
                        &want_fswatch);
    }

    /* ---- output ---- */
    char *stem = derive_stem(input);
    if (!outname)
        outname = stem;

    char *header_path = NULL;
    if (lib_kind)
        outname = lib_paths(outname, input, &header_path);
    char gen_path[1024];
    snprintf(gen_path, sizeof(gen_path), "%s.gen.c", outname);
    if (!use_rt_cache)
        write_file(gen_path, out.data, out.len);
    else if (du.nunits == 1)
        write_two_parts(gen_path, du.common_h.data, du.common_h.len,
                        du.units[0].data, du.units[0].len);

    if (lib_kind)
        write_file(header_path, codegen_lib_header(),
                   strlen(codegen_lib_header()));

    if (emit_c) {
        fputs("wrote ", stdout);
        fputs(gen_path, stdout);
        fputc(10, stdout);
        return 0;
    }

    /* ---- backend: invoke the system C compiler ----
     * Collector and scheduler live in runtime/ and are spliced into
     * the generated C; compiled programs do not link libgc. */

    /* net.tls_* needs OpenSSL, and crypto does too -- located only when
     * the program actually uses it. See find_openssl. */
    char tlsflags[1024] = "-lssl -lcrypto";
    const char *openssl_source = "";
    if (want_tls || want_crypto)
        openssl_source = find_openssl(tlsflags, sizeof(tlsflags));

    char cc_cmd[PATH_MAX];
    if (!resolve_cc(cc_cmd, sizeof(cc_cmd))) {
        dev_units_free(&du);
        free(rt_out.data);
        free(rt_dir);
        free(obj_dir);
        free(link_dir);
        free(pch_dir);
        return 1;
    }

    char rt_obj[PATH_MAX] = "";
    if (use_rt_cache) {
        StrBuf tcflags;
        sb_init(&tcflags);
        if (want_tls || want_crypto) {
            const char *p = tlsflags;
            while (*p) {
                while (*p == ' ' || *p == '\t')
                    p++;
                if (!*p)
                    break;
                const char *tok = p;
                int in_sq = 0, in_dq = 0;
                while (*p) {
                    if (*p == '\'' && !in_dq)
                        in_sq = !in_sq;
                    else if (*p == '"' && !in_sq)
                        in_dq = !in_dq;
                    else if ((*p == ' ' || *p == '\t') && !in_sq && !in_dq)
                        break;
                    p++;
                }
                size_t tlen = (size_t)(p - tok);
                int take_one = (tlen >= 2 && tok[0] == '-' &&
                                (tok[1] == 'I' || tok[1] == 'D')) ||
                               (tlen >= 8 && strncmp(tok, "-isystem", 8) == 0);
                int need_next = (tlen == 2 && tok[0] == '-' &&
                                 (tok[1] == 'I' || tok[1] == 'D')) ||
                                (tlen == 8 && strncmp(tok, "-isystem", 8) == 0);
                if (take_one) {
                    if (tcflags.len)
                        sb_append(&tcflags, " ");
                    sb_append_n(&tcflags, tok, tlen);
                    if (need_next) {
                        while (*p == ' ' || *p == '\t')
                            p++;
                        const char *arg = p;
                        in_sq = 0;
                        in_dq = 0;
                        while (*p) {
                            if (*p == '\'' && !in_dq)
                                in_sq = !in_sq;
                            else if (*p == '"' && !in_sq)
                                in_dq = !in_dq;
                            else if ((*p == ' ' || *p == '\t') && !in_sq && !in_dq)
                                break;
                            p++;
                        }
                        if (p > arg) {
                            sb_append(&tcflags, " ");
                            sb_append_n(&tcflags, arg, (size_t)(p - arg));
                        }
                    }
                }
            }
        }
        if ((want_compress & 14) && target_is_darwin(target_triple)) {
            if (exists("/opt/homebrew/include")) {
                if (tcflags.len) sb_append(&tcflags, " ");
                sb_append(&tcflags, "-I/opt/homebrew/include");
            } else if (exists("/usr/local/include")) {
                if (tcflags.len) sb_append(&tcflags, " ");
                sb_append(&tcflags, "-I/usr/local/include");
            }
        }
        const char *tc = tcflags.data ? tcflags.data : "";
        const char *cflags = asan_build
                                 ? "-O0 -fwrapv -DSL_DEV_BUILD=1" DEV_ASAN_CFLAGS
                                 : "-O0 -fwrapv -DSL_DEV_BUILD=1";
        SlSha256 hs;
        project_sha256_init(&hs);
        project_sha256_update(&hs, "rt-v1", 6);
        project_sha256_update(&hs, cc_cmd, strlen(cc_cmd) + 1);
        project_sha256_update(&hs, cflags, strlen(cflags) + 1);
        project_sha256_update(&hs, tc, strlen(tc) + 1);
        project_sha256_update(&hs, rt_out.data, rt_out.len);
        char *rt_hex = project_sha256_final_hex(&hs);
        snprintf(rt_obj, sizeof(rt_obj), "%s/%s.o", rt_dir, rt_hex);
        if (!exists(rt_obj)) {
            char rt_tmp_c[PATH_MAX];
            char rt_tmp_o[PATH_MAX];
            snprintf(rt_tmp_c, sizeof(rt_tmp_c), "%s/%s.%ld.c", rt_dir, rt_hex,
                     (long)getpid());
            snprintf(rt_tmp_o, sizeof(rt_tmp_o), "%s/%s.%ld.o", rt_dir, rt_hex,
                     (long)getpid());
            write_file(rt_tmp_c, rt_out.data, rt_out.len);
            StrBuf rcmd;
            sb_init(&rcmd);
            sb_append(&rcmd, cc_cmd);
            sb_append(&rcmd, " ");
            sb_append(&rcmd, cflags);
            if (*tc) {
                sb_append(&rcmd, " ");
                sb_append(&rcmd, tc);
            }
            sb_append(&rcmd, " -c ");
            sb_append(&rcmd, rt_tmp_c);
            sb_append(&rcmd, " -o ");
            sb_append(&rcmd, rt_tmp_o);
            char *rt_cc_out = NULL;
            int rt_status = run_capture(rcmd.data, &rt_cc_out);
            remove(rt_tmp_c);
            free(rcmd.data);
            if (rt_status != 0) {
                if (rt_cc_out)
                    fputs(rt_cc_out, stderr);
                remove(rt_tmp_o);
                free(rt_cc_out);
                free(rt_hex);
                free(tcflags.data);
                dev_units_free(&du);
                free(rt_out.data);
                free(rt_dir);
                free(obj_dir);
                free(link_dir);
                free(pch_dir);
                if (!use_rt_cache || du.nunits == 1)
                    remove(gen_path);
                return 1;
            }
            free(rt_cc_out);
            if (rename(rt_tmp_o, rt_obj) != 0) {
                if (exists(rt_obj))
                    remove(rt_tmp_o);
                else
                    snprintf(rt_obj, sizeof(rt_obj), "%s", rt_tmp_o);
            }
        } else {
            utimes(rt_obj, NULL);
        }
        free(rt_hex);
        free(tcflags.data);
    }
    free(rt_out.data);
    free(rt_dir);

    int nlinks = 0;
    char **link_libs = collect_link_libs(&pkgs, &nlinks);
    int nsrcs = 0;
    char **link_srcs = collect_link_sources(&pkgs, &nsrcs);
    char **link_objs =
        (char **)xmalloc((size_t)(nsrcs + 1) * sizeof(char *));

    StrBuf ltail;
    sb_init(&ltail);
    /* before the libraries, which they may use */
    for (int i = 0; i < nsrcs; i++) {
        link_objs[i] = compile_link_source(link_srcs[i], i, cc_cmd,
                                           use_rt_cache ? obj_dir : NULL);
        if (!link_objs[i]) {
            for (int k = 0; k < i && !use_rt_cache; k++)
                remove(link_objs[k]);
            return 1;
        }
        sb_append(&ltail, " '");
        sb_append(&ltail, link_objs[i]);
        sb_append(&ltail, "'");
    }
    /* a static library is an object the linker makes from these */
    char *lib_obj = lib_kind == LIB_STATIC ? xasprintf("%s.o", outname) : NULL;
    sb_append(&ltail, " -o ");
    sb_append(&ltail, lib_obj ? lib_obj : outname);
    size_t libs_at = ltail.len;
    sb_append(&ltail, " -lpthread");
    sb_append(&ltail, " -lm");
    if (want_tls || want_crypto) {
        sb_append(&ltail, " ");
        sb_append(&ltail, tlsflags);
    }
    if (want_dns && !target_is_musl(target_triple))
        sb_append(&ltail, " -lresolv");
    if (want_sql)
        sb_append(&ltail, " -lsqlite3");
    if (want_compress) {
        sb_append(&ltail, " -lz");
        if ((want_compress & 14) && target_is_darwin(target_triple)) {
            if (exists("/opt/homebrew/include"))
                sb_append(&ltail, " -I/opt/homebrew/include -L/opt/homebrew/lib");
            else if (exists("/usr/local/include"))
                sb_append(&ltail, " -I/usr/local/include -L/usr/local/lib");
        }
        if (want_compress & 2)
            sb_append(&ltail, " -lzstd");
        if (want_compress & 4)
            sb_append(&ltail, " -lbrotlienc -lbrotlidec");
        if (want_compress & 8)
            sb_append(&ltail, " -llz4");
    }
    if (want_fswatch && target_is_darwin(target_triple))
        sb_append(&ltail, " -framework CoreServices");
    for (int i = 0; i < nlinks; i++) {
        sb_append(&ltail, " -l");
        sb_append(&ltail, link_libs[i]);
    }
    if (static_build)
        sb_append(&ltail, " -static");

    char *lib_deps = lib_kind == LIB_STATIC ? xstrdup(ltail.data + libs_at)
                                            : NULL;
    if (lib_deps) { /* the program that links it links these */
        ltail.len = libs_at;
        ltail.data[libs_at] = '\0';
    }

    const char *release_flags = " -O3 -fwrapv ";
    /* SL_RC_NO_TCACHE: the RC allocator's per-worker cache is shared by
       every task that runs on a worker, and TSan sees each task as a
       fiber of its own, so two tasks reusing a cached block on one thread
       read as a race. Every block goes straight to malloc/free instead,
       which TSan understands. */
    const char *race_flags =
        " -O1 -g1 -fno-omit-frame-pointer -fsanitize=thread -fwrapv "
        "-DSL_RACE_BUILD=1 -DSL_RC_NO_TCACHE=1 -DSL_DEV_BUILD=1 ";
    const char *asan_flags =
        " -O1 -g -fno-omit-frame-pointer -fsanitize=address -fwrapv "
        "-DSL_RC_NO_TCACHE=1 -DSL_DEV_BUILD=1 ";
    const char *mode_flags = race_build ? race_flags
                             : asan_build ? asan_flags
                             : dev_build ? " -O0 -fwrapv -DSL_DEV_BUILD=1 "
                                         : release_flags;
    char *unit_cflags = xasprintf("-O0 -fwrapv -DSL_DEV_BUILD=1%s -Wframe-larger-than=%d",
                                  asan_build ? DEV_ASAN_CFLAGS : "",
                                  frame_limit());

    /* Compile, and if the compiler reports a slang function with a large
     * frame, regenerate it behind an entry guard and compile again. */
    int status = 0;
    char *cc_out = NULL;
    const char **guard_syms = (const char **)cached.syms;
    int *guard_frames = cached.frames;
    int nguard = cached.n;
    int ever_changed = 0;
    int any_obj_hit = 0;
    int wrote_gen_path = (!use_rt_cache || du.nunits == 1);

    for (int round = 0;; round++) {
        int changed = 0;
        if (use_rt_cache && du.nunits > 1) {
            char **uobjs = (char **)xmalloc(sizeof(char *) * (size_t)du.nunits);
            int *uis_tmp = (int *)xmalloc(sizeof(int) * (size_t)du.nunits);
            memset(uobjs, 0, sizeof(char *) * (size_t)du.nunits);
            memset(uis_tmp, 0, sizeof(int) * (size_t)du.nunits);
            StrBuf round_out;
            sb_init(&round_out);
            int round_hits = 0;
            int comp_rc = compile_dev_units_parallel(
                &du, obj_dir, pch_dir, cc_cmd, unit_cflags,
                round < FRAME_ROUNDS_MAX, &guard_syms, &guard_frames, &nguard,
                uobjs, uis_tmp, &round_hits, &changed, &round_out);
            if (round_hits)
                any_obj_hit = 1;
            if (changed)
                ever_changed = 1;
            if (comp_rc != 0) {
                status = 1;
                free(cc_out);
                cc_out = round_out.data ? round_out.data : xstrdup("");
                write_dev_units_dump(gen_path, &du);
                wrote_gen_path = 1;
                for (int u = 0; u < du.nunits; u++) {
                    if (uis_tmp[u] && uobjs[u])
                        remove(uobjs[u]);
                    free(uobjs[u]);
                }
                free(uobjs);
                free(uis_tmp);
                break;
            }
            if (!changed || round >= FRAME_ROUNDS_MAX) {
                StrBuf lhb;
                sb_init(&lhb);
                sb_append(&lhb, "link-v1");
                sb_append_n(&lhb, "\0", 1);
                sb_append(&lhb, cc_cmd);
                sb_append_n(&lhb, "\0", 1);
                sb_append(&lhb, mode_flags);
                sb_append_n(&lhb, "\0", 1);
                for (int u = 0; u < du.nunits; u++) {
                    sb_append(&lhb, uobjs[u]);
                    sb_append_n(&lhb, "\0", 1);
                }
                sb_append(&lhb, rt_obj);
                sb_append_n(&lhb, "\0", 1);
                sb_append(&lhb, ltail.data);
                char *link_hex = project_sha256_hex(lhb.data, lhb.len);
                free(lhb.data);
                char *stamp_path = link_stamp_path(link_dir, outname);
                char *link_out = NULL;
                if (link_stamp_matches(stamp_path, link_hex, outname)) {
                    status = 0;
                } else {
                    StrBuf lcmd;
                    sb_init(&lcmd);
                    sb_append(&lcmd, cc_cmd);
                    sb_append(&lcmd, mode_flags);
                    for (int u = 0; u < du.nunits; u++) {
                        sb_append(&lcmd, " ");
                        sb_append(&lcmd, uobjs[u]);
                    }
                    sb_append(&lcmd, " ");
                    sb_append(&lcmd, rt_obj);
                    sb_append(&lcmd, ltail.data);
                    status = run_capture(lcmd.data, &link_out);
                    free(lcmd.data);
                    if (status == 0)
                        link_stamp_save(stamp_path, link_hex, outname);
                }
                free(stamp_path);
                free(link_hex);
                for (int u = 0; u < du.nunits; u++) {
                    if (uis_tmp[u] && uobjs[u])
                        remove(uobjs[u]);
                    free(uobjs[u]);
                }
                free(uobjs);
                free(uis_tmp);
                if (link_out && link_out[0])
                    sb_append(&round_out, link_out);
                free(link_out);
                free(cc_out);
                cc_out = round_out.data ? round_out.data : xstrdup("");
                if (status != 0) {
                    write_dev_units_dump(gen_path, &du);
                    wrote_gen_path = 1;
                }
                break;
            }
            free(round_out.data);
            for (int u = 0; u < du.nunits; u++)
                free(uobjs[u]);
            free(uobjs);
            free(uis_tmp);
        } else {
            StrBuf scmd;
            sb_init(&scmd);
            sb_append(&scmd, cc_cmd);
            if (target_triple && cc_accepts_target_flag(cc_cmd))
                sb_append(&scmd, xasprintf(" -target %s", target_triple));
            if (sysroot_dir && *sysroot_dir)
                sb_append(&scmd, xasprintf(" -I'%s/include' -L'%s/lib'",
                                           sysroot_dir, sysroot_dir));
            sb_append(&scmd, mode_flags);
            if (lib_kind)
                sb_append(&scmd, lib_link_flags(outname));
            sb_append(&scmd, xasprintf("-Wframe-larger-than=%d ", frame_limit()));
            sb_append(&scmd, gen_path);
            if (use_rt_cache && rt_obj[0]) {
                sb_append(&scmd, " ");
                sb_append(&scmd, rt_obj);
            }
            sb_append(&scmd, ltail.data);
            free(cc_out);
            status = run_capture(scmd.data, &cc_out);
            free(scmd.data);
            if (status != 0)
                break;
            changed =
                apply_frame_diags(cc_out, &guard_syms, &guard_frames, &nguard);
            if (changed)
                ever_changed = 1;
            if (!changed || round >= FRAME_ROUNDS_MAX)
                break;
        }
        /* Fresh AST: codegen canonicalizes types in place, so a second run
         * over the same tree is not safe. */
        PkgList pkgs2;
        int main2 = load_packages(input, &pkgs2);
        codegen_set_frame_guards(guard_syms, guard_frames, nguard);
        int t2 = 0, d2 = 0, c2 = 0, s2 = 0, z2 = 0, w2 = 0;
        if (use_rt_cache) {
            StrBuf rt_unused;
            sb_init(&rt_unused);
            dev_units_free(&du);
            codegen_program_dev_units(pkgs2.items, pkgs2.count, main2,
                                      &rt_unused, &du, &t2, &d2, &c2, &s2,
                                      &z2, &w2);
            free(rt_unused.data);
            if (du.nunits == 1) {
                write_two_parts(gen_path, du.common_h.data, du.common_h.len,
                                du.units[0].data, du.units[0].len);
                wrote_gen_path = 1;
            }
        } else {
            StrBuf out2;
            sb_init(&out2);
            codegen_program(pkgs2.items, pkgs2.count, main2, &out2, &t2, &d2,
                            &c2, &s2, &z2, &w2);
            write_file(gen_path, out2.data, out2.len);
            wrote_gen_path = 1;
            free(out2.data);
        }
    }
    free(unit_cflags);
    for (int i = 0; i < nsrcs && !use_rt_cache; i++)
        remove(link_objs[i]);
    free(link_objs);
    free(ltail.data);
    free(link_dir);
    free(pch_dir);
    dev_units_free(&du);
    if (status == 0 && frame_cache) {
        if (!any_obj_hit)
            frame_cache_save(frame_cache, cc_out);
        else if (ever_changed)
            frame_cache_write(frame_cache, guard_syms, guard_frames, nguard);
    }
    if (status == 0) {
        /* Every compiler message except the frame report, unchanged. */
        char *rest = strip_frame_diags(cc_out);
        if (rest[0])
            fputs(rest, stderr);
    } else {
        fputs(cc_out, stderr);
    }
    if (status != 0) {
        free(obj_dir);
        fputs("slang: C compilation failed; generated code kept at ", stderr);
        fputs(gen_path, stderr);
        fputc(10, stderr);
        if ((want_tls || want_crypto) && !openssl_source) {
            if (target_triple && !target_matches_host(target_triple)) {
                fputs("slang: note: this program uses TLS or crypto while cross-compiling.\n"
                      "       Point OPENSSL_DIR=/path/to/target-openssl or --sysroot <dir> at target headers and static libs.\n",
                      stderr);
            } else {
                /* Worded as a condition, not a diagnosis: slangc could not
                   locate OpenSSL, but the compile may have failed for another
                   reason, or found headers through a path slangc cannot see. */
                fputs("slang: note: this program uses TLS or crypto, and slangc "
                      "could not locate OpenSSL.\n"
                      "       If the error above is about openssl/ headers, install "
                      "it (macOS: brew install openssl;\n"
                      "       Debian/Ubuntu: apt install libssl-dev) or set "
                      "OPENSSL_DIR=/path/to/openssl.\n",
                      stderr);
            }
        }
        return 1;
    }

    if (lib_obj && !archive_lib(lib_obj, outname))
        return 1;
    if (!keep_c && wrote_gen_path)
        remove(gen_path);
    if (use_rt_cache)
        prune_dev_cache(obj_dir);
    free(obj_dir);

    if (run) {
        char rcmd[1100];
        /* a bare name (no '/') needs './' to run without relying on
         * PATH; a name that already contains a path (relative or
         * absolute, e.g. from -o /tmp/foo) must be used as-is */
        snprintf(rcmd, sizeof(rcmd), "%s%s", strchr(outname, '/') ? "" : "./",
                 outname);
        status = system(rcmd);
        /* Pass the program's own outcome through rather than flattening
           every failure to 1: `slangc main.sl --run; echo $?` should say
           what the program said, and a signal death -- SIGPIPE's 141 above
           all -- is the clue a failing test most needs. The shell's 128+N
           convention is used for signals. */
        if (status == -1)
            return 1;
        if (WIFSIGNALED(status)) {
            int sig = WTERMSIG(status);
            fprintf(stderr, "slang: program killed by signal %d (%s)\n", sig,
                    strsignal(sig));
            return 128 + sig;
        }
        if (WIFEXITED(status))
            return WEXITSTATUS(status);
        return 1;
    }

    if (lib_kind) {
        printf("compiled %s -> %s and %s\n", input, outname, header_path);
        if (lib_deps)
            printf("link with:%s\n", lib_deps);
        return 0;
    }
    fputs("compiled ", stdout);
    fputs(input, stdout);
    fputs(" -> ", stdout);
    fputs(outname, stdout);
    fputc(10, stdout);
    return 0;
}

int main(int argc, char **argv) {
    const char *input = NULL;
    const char *outname = NULL;
    int emit_c = 0, keep_c = 0, run = 0, want_mir_dump = 0;

    /* SLANG_DEV=1 makes every build a development build, `slangc test`'s
       included: what zokor watch and a whole test suite in dev mode use. */
    const char *dev_env = getenv("SLANG_DEV");
    if (dev_env && dev_env[0] && strcmp(dev_env, "0"))
        dev_build = 1;
    const char *race_env = getenv("SLANG_RACE");
    if (race_env && race_env[0] && strcmp(race_env, "0"))
        race_build = 1;
    const char *asan_env = getenv("SLANG_ASAN");
    if (asan_env && asan_env[0] && strcmp(asan_env, "0"))
        asan_build = 1;
    const char *mem_env = getenv("SLANG_MEM");
    if (mem_env && mem_env[0]) {
        if (!strcmp(mem_env, "gc")) {
            fputs("slang: SLANG_MEM=gc was removed with the tracing collector; programs use reference counting (--mem=tritier, the default), and gc mode now frees nothing\n", stderr);
            return 1;
        } else if (strcmp(mem_env, "tritier")) {
            fprintf(stderr, "slang: unknown SLANG_MEM '%s' (expected 'tritier')\n", mem_env);
            return 1;
        }
    }
    const char *mem_verify_env = getenv("SLANG_MEM_VERIFY");
    if (mem_verify_env && mem_verify_env[0] && strcmp(mem_verify_env, "0"))
        mem_verify = 1;
    codegen_set_mem_verify(mem_verify);
    const char *static_env = getenv("SLANG_STATIC");
    if (static_env && static_env[0] && strcmp(static_env, "0"))
        static_build = 1;
    const char *cc_env = getenv("SLANG_CC");
    if (cc_env && cc_env[0])
        cc_override = cc_env;
    const char *sysroot_env = getenv("SLANG_SYSROOT");
    if (sysroot_env && sysroot_env[0])
        sysroot_dir = sysroot_env;
    static char target_buf[128];
    const char *target_env = getenv("SLANG_TARGET");
    if (target_env && target_env[0]) {
        if (!resolve_target_triple(target_env, target_buf, sizeof(target_buf))) {
            fprintf(stderr, "slang: unknown target '%s'\n", target_env);
            return 1;
        }
        target_triple = target_buf;
    }

    if (argc >= 2 && !strcmp(argv[1], "get")) {
        sl_compiler_argv0 = argv[0];
        return cmd_get(argc >= 3 ? argv[2] : NULL);
    }
    if (argc >= 2 && !strcmp(argv[1], "test")) {
        sl_compiler_argv0 = argv[0];
        return cmd_test(argc, argv);
    }
    if (argc >= 2 && !strcmp(argv[1], "new")) {
        sl_compiler_argv0 = argv[0];
        return cmd_new(argc >= 3 ? argv[2] : NULL);
    }
    if (argc >= 2 && !strcmp(argv[1], "doc")) {
        sl_compiler_argv0 = argv[0];
        return cmd_doc(argc, argv);
    }
    if (argc >= 2 && !strcmp(argv[1], "bind")) {
        static char header_cc[PATH_MAX];
        if (!resolve_cc(header_cc, sizeof(header_cc)))
            return 1;
        cheader_cc = header_cc;
        return cmd_bind(argc, argv);
    }
    if (argc >= 2 && (!strcmp(argv[1], "--version") ||
                      !strcmp(argv[1], "-V"))) {
        fputs("slangc " SLANG_VERSION "\n", stdout);
        return 0;
    }

    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "-o")) {
            if (i + 1 >= argc) {
                fputs("slang: -o requires a name", stderr);
                fputc(10, stderr);
                return 1;
            }
            outname = argv[++i];
        } else if (!strcmp(argv[i], "--target")) {
            if (i + 1 >= argc) {
                fputs("slang: --target requires a value\n", stderr);
                return 1;
            }
            if (!resolve_target_triple(argv[++i], target_buf,
                                       sizeof(target_buf))) {
                fprintf(stderr, "slang: unknown target '%s'\n", argv[i]);
                return 1;
            }
            target_triple = target_buf;
        } else if (!strcmp(argv[i], "--static")) {
            static_build = 1;
        } else if (!strcmp(argv[i], "--cc")) {
            if (i + 1 >= argc) {
                fputs("slang: --cc requires a command\n", stderr);
                return 1;
            }
            cc_override = argv[++i];
        } else if (!strcmp(argv[i], "--sysroot")) {
            if (i + 1 >= argc) {
                fputs("slang: --sysroot requires a directory\n", stderr);
                return 1;
            }
            sysroot_dir = argv[++i];
        } else if (!strcmp(argv[i], "--lib")) {
            const char *kind = i + 1 < argc ? argv[++i] : "";
            if (!strcmp(kind, "shared"))
                lib_kind = LIB_SHARED;
            else if (!strcmp(kind, "static"))
                lib_kind = LIB_STATIC;
            else {
                fputs("slang: --lib requires 'shared' or 'static'\n", stderr);
                return 1;
            }
        } else if (!strcmp(argv[i], "--emit-c")) {
            emit_c = 1;
        } else if (!strcmp(argv[i], "--keep-c")) {
            keep_c = 1;
        } else if (!strcmp(argv[i], "--run")) {
            run = 1;
        } else if (!strcmp(argv[i], "--dev")) {
            dev_build = 1;
        } else if (!strcmp(argv[i], "--race")) {
            race_build = 1;
        } else if (!strcmp(argv[i], "--asan")) {
            asan_build = 1;
        } else if (!strncmp(argv[i], "--mem=", 6)) {
            const char *m = argv[i] + 6;
            /* reference counting is the only mode: tritier is accepted */
            if (!strcmp(m, "gc")) {
                fputs("slang: --mem=gc was removed with the tracing collector; programs use reference counting (--mem=tritier, the default), and gc mode now frees nothing\n", stderr);
                return 1;
            } else if (strcmp(m, "tritier")) {
                fprintf(stderr, "slang: unknown --mem mode '%s' (expected 'tritier')\n", m);
                return 1;
            }
            codegen_set_mem_verify(mem_verify);
        } else if (!strcmp(argv[i], "--warn-races")) {
            codegen_set_warn_races(1);
        } else if (!strcmp(argv[i], "--warn-races=all")) {
            codegen_set_warn_races(2);
        } else if (!strcmp(argv[i], "--mem-verify")) {
            mem_verify = 1;
            codegen_set_mem_verify(mem_verify);
        } else if (!strcmp(argv[i], "--json")) {
            diag_json = 1;
        } else if (!strcmp(argv[i], "--dump-mir")) {
            want_mir_dump = 1;
        } else if (!strcmp(argv[i], "-h") || !strcmp(argv[i], "--help")) {
            print_usage();
            return 0;
        } else if (argv[i][0] == '-') {
            fputs("slang: unknown option: ", stderr);
            fputs(argv[i], stderr);
            fputc(10, stderr);
            print_usage();
            return 1;
        } else if (!input) {
            input = argv[i];
        } else {
            fputs("slang: multiple input files given", stderr);
            fputc(10, stderr);
            return 1;
        }
    }

    sl_compiler_argv0 = argv[0];

    if (!input) {
        print_usage();
        return 1;
    }

    if (static_build && target_is_darwin(target_triple)) {
        fputs("slang: --static is not supported on macOS/Darwin targets "
              "(Apple does not support static libSystem)\n",
              stderr);
        return 1;
    }
    if (lib_kind && (run || static_build || mem_verify)) {
        fprintf(stderr, "slang: --lib cannot be combined with %s\n",
                run ? "--run: C runs it, not slangc"
                : static_build ? "--static; use --lib static"
                               : "--mem-verify: a library has no exit to "
                                 "check at");
        return 1;
    }
    if (static_build && race_build) {
        fputs("slang: --static cannot be combined with --race\n", stderr);
        return 1;
    }
    if (static_build && asan_build) {
        fputs("slang: --static cannot be combined with --asan\n", stderr);
        return 1;
    }
    if (race_build && asan_build) {
        fputs("slang: --race and --asan cannot be combined\n", stderr);
        return 1;
    }
    if (run && target_triple && !target_matches_host(target_triple)) {
        fprintf(stderr,
                "slang: cannot use --run when cross-compiling for '%s'\n",
                target_triple);
        return 1;
    }

    return build(input, outname, emit_c, keep_c, run, want_mir_dump);
}
