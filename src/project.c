#include "project.h"
#include "common.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <limits.h>
#include <stdint.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#define MAX_PACKAGE_EXCLUDES 64

static void project_error(const char *fmt, ...) {
    va_list ap;
    fputs("slang: ", stderr);
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    fputc(10, stderr);
    exit(1);
}

int project_is_dir(const char *path) {
    struct stat st;
    return path && stat(path, &st) == 0 && S_ISDIR(st.st_mode);
}

/* Package paths are relative paths inside a repository. Anything that
 * could climb out of the checkout ("..", a leading "/") is refused
 * before it reaches either the loader or Git's sparse-checkout patterns. */
static int is_pkg_subdir(const char *s) {
    if (!s || !*s || *s == '/')
        return 0;
    int seg = 0;
    for (const char *c = s; ; c++) {
        if (*c == '/' || !*c) {
            if (seg == 0)
                return 0;
            seg = 0;
            if (!*c)
                return 1;
            continue;
        }
        if (*c == '.' && seg == 0 && (c[1] == '.' || c[1] == '/' || !c[1]))
            return 0;
        if (!(isalnum((unsigned char)*c) || *c == '_' || *c == '-' ||
              *c == '.'))
            return 0;
        seg++;
    }
}

static int is_ident(const char *s) {
    if (!s || !s[0])
        return 0;
    if (!(isalpha((unsigned char)s[0]) || s[0] == '_'))
        return 0;
    for (const char *p = s + 1; *p; p++) {
        if (!(isalnum((unsigned char)p[0]) || *p == '_'))
            return 0;
    }
    return 1;
}

static char *join2(const char *a, const char *b) {
    return xasprintf("%s/%s", a, b);
}

char *project_find_root(const char *start_dir) {
    char cur[PATH_MAX];
    if (!realpath(start_dir, cur))
        return NULL;
    for (;;) {
        char *cand = join2(cur, "slang.project");
        if (access(cand, R_OK) == 0)
            return xstrdup(cur);
        if (!strcmp(cur, "/") || !cur[0])
            return NULL;
        char *slash = strrchr(cur, '/');
        if (!slash)
            return NULL;
        if (slash == cur)
            cur[1] = '\0';
        else
            *slash = '\0';
    }
}

static char *skip_ws(char *p) {
    while (*p == ' ' || *p == '\t')
        p++;
    return p;
}

static char *cut_word(char **pp) {
    char *p = skip_ws(*pp);
    if (!*p)
        return NULL;
    char *s = p;
    while (*p && *p != ' ' && *p != '\t')
        p++;
    if (*p) {
        *p = '\0';
        p++;
    }
    *pp = p;
    return s;
}

static void strip_comment(char *line) {
    char *h = strchr(line, '#');
    if (h)
        *h = '\0';
    size_t n = strlen(line);
    while (n && (line[n - 1] == ' ' || line[n - 1] == '\t' ||
                 line[n - 1] == '\r')) {
        line[--n] = '\0';
    }
}

static SlPkgPin *find_pin(SlProject *p, const char *name) {
    for (int i = 0; i < p->npins; i++) {
        if (!strcmp(p->pins[i].name, name))
            return &p->pins[i];
    }
    return NULL;
}

SlPkgPin *project_find_pin(SlProject *p, const char *name) {
    return p ? find_pin(p, name) : NULL;
}

static const char *dir_of(const SlPkgPin *p) { return p->dir ? p->dir : ""; }

static SlPkgPin *add_pin(SlProject *p, const char *name, const char *git,
                         const char *tag, const char *dir) {
    SlPkgPin *e = find_pin(p, name);
    if (e) {
        if (strcmp(e->git, git) || strcmp(e->tag, tag))
            project_error("package '%s' needed as %s @ %s and %s @ %s", name,
                          e->git, e->tag, git, tag);
        if (strcmp(dir_of(e), dir ? dir : ""))
            project_error("package '%s' needed from dir '%s' and dir '%s'",
                          name, dir_of(e), dir ? dir : "");
        return e;
    }
    if (p->npins % 8 == 0)
        p->pins = (SlPkgPin *)xrealloc(p->pins,
                                       (p->npins + 8) * sizeof(SlPkgPin));
    SlPkgPin *pin = &p->pins[p->npins++];
    pin->name = xstrdup(name);
    pin->git = xstrdup(git);
    pin->tag = xstrdup(tag);
    pin->dir = dir && dir[0] ? xstrdup(dir) : NULL;
    pin->hash = NULL;
    pin->verified = 0;
    return pin;
}

static void add_exclude(SlProject *p, const char *dir, const char *path,
                        int lineno) {
    if (!dir || !is_pkg_subdir(dir) || p->nexcludes >= MAX_PACKAGE_EXCLUDES)
        project_error("%s:%d: expected 'exclude <subdir>' (up to %d paths)",
                      path, lineno, MAX_PACKAGE_EXCLUDES);
    for (int i = 0; i < p->nexcludes; i++) {
        if (!strcmp(p->excludes[i], dir))
            project_error("%s:%d: duplicate exclude '%s'", path, lineno,
                          dir);
    }
    p->excludes = (char **)xrealloc(
        p->excludes, (size_t)(p->nexcludes + 1) * sizeof(char *));
    p->excludes[p->nexcludes++] = xstrdup(dir);
}

static void parse_project_file(SlProject *p, char *src, const char *path) {
    int lineno = 0;
    char *save = NULL;
    for (char *line = src; line; line = save) {
        save = strchr(line, '\n');
        if (save) {
            *save = '\0';
            save++;
        }
        lineno++;
        strip_comment(line);
        char *cur = skip_ws(line);
        if (!*cur)
            continue;
        char *kw = cut_word(&cur);
        if (!kw)
            continue;
        if (!strcmp(kw, "name")) {
            char *v = cut_word(&cur);
            if (!v || cut_word(&cur) || !is_ident(v))
                project_error("%s:%d: expected 'name <ident>'", path, lineno);
            if (p->name)
                project_error("%s:%d: duplicate name", path, lineno);
            p->name = xstrdup(v);
        } else if (!strcmp(kw, "version")) {
            char *v = cut_word(&cur);
            if (!v || cut_word(&cur))
                project_error("%s:%d: expected 'version <value>'", path,
                              lineno);
            if (p->version)
                project_error("%s:%d: duplicate version", path, lineno);
            p->version = xstrdup(v);
        } else if (!strcmp(kw, "exclude")) {
            char *dir = cut_word(&cur);
            if (cut_word(&cur))
                project_error("%s:%d: expected 'exclude <subdir>'", path,
                              lineno);
            add_exclude(p, dir, path, lineno);
        } else if (!strcmp(kw, "pkg")) {
            char *name = cut_word(&cur);
            char *gkw = cut_word(&cur);
            char *git = cut_word(&cur);
            char *tkw = cut_word(&cur);
            char *tag = cut_word(&cur);
            char *dkw = cut_word(&cur);
            char *dir = NULL;
            if (dkw) {
                dir = cut_word(&cur);
                if (strcmp(dkw, "dir") || !dir || !is_pkg_subdir(dir) ||
                    cut_word(&cur))
                    project_error("%s:%d: expected 'pkg <name> git <url> tag "
                                  "<tag> [dir <subdir>]'",
                                  path, lineno);
            }
            if (!name || !is_ident(name) || !gkw || strcmp(gkw, "git") ||
                !git || !tkw || strcmp(tkw, "tag") || !tag)
                project_error("%s:%d: expected 'pkg <name> git <url> tag <tag> "
                              "[dir <subdir>]'",
                              path, lineno);
            add_pin(p, name, git, tag, dir);
        } else {
            project_error("%s:%d: unknown field '%s'", path, lineno, kw);
        }
    }
}

static SlProject *parse_project_path(const char *path) {
    SlProject *p = (SlProject *)xmalloc(sizeof(SlProject));
    memset(p, 0, sizeof(SlProject));
    parse_project_file(p, read_entire_file(path), path);
    return p;
}

static SlProject *read_package_manifest(const char *dir) {
    char *path = join2(dir, "slang.project");
    struct stat st;
    if (lstat(path, &st) != 0) {
        if (errno == ENOENT)
            return NULL;
        project_error("cannot inspect package manifest '%s'", path);
    }
    if (!S_ISREG(st.st_mode))
        project_error("package manifest '%s' must be a regular file", path);
    return parse_project_path(path);
}

/* The `exclude` of `m` that holds repository-relative `rel`, or NULL. */
static const char *excluding(const SlProject *m, const char *rel) {
    for (int i = 0; i < m->nexcludes; i++) {
        size_t n = strlen(m->excludes[i]);
        if (!strncmp(rel, m->excludes[i], n) &&
            (rel[n] == '/' || rel[n] == '\0'))
            return m->excludes[i];
    }
    return NULL;
}

static void ingest_dep_project(SlProject *p, const char *dir) {
    SlProject *dep = read_package_manifest(dir);
    if (!dep)
        return;
    for (int i = 0; i < dep->npins; i++)
        add_pin(p, dep->pins[i].name, dep->pins[i].git, dep->pins[i].tag,
                dep->pins[i].dir);
}

static void parse_lock_file(SlProject *p, char *src, const char *path) {
    int lineno = 0;
    char *save = NULL;
    for (char *line = src; line; line = save) {
        save = strchr(line, '\n');
        if (save) {
            *save = '\0';
            save++;
        }
        lineno++;
        strip_comment(line);
        char *cur = skip_ws(line);
        if (!*cur)
            continue;
        char *name = cut_word(&cur);
        char *hash = cut_word(&cur);
        char *gkw = cut_word(&cur);
        char *git = NULL;
        char *tag = NULL;
        char *dir = NULL;
        if (!name || !hash)
            project_error("%s:%d: expected '<name> sha256:<hex>'", path, lineno);
        if (gkw) {
            git = cut_word(&cur);
            char *tkw = cut_word(&cur);
            tag = cut_word(&cur);
            char *dkw = cut_word(&cur);
            if (dkw) {
                dir = cut_word(&cur);
                if (strcmp(dkw, "dir") || !dir || !is_pkg_subdir(dir) ||
                    cut_word(&cur))
                    project_error("%s:%d: expected '<name> sha256:<hex> git "
                                  "<url> tag <tag> [dir <subdir>]'",
                                  path, lineno);
            }
            if (strcmp(gkw, "git") || !git || !tkw || strcmp(tkw, "tag") ||
                !tag)
                project_error(
                    "%s:%d: expected '<name> sha256:<hex> git <url> tag <tag>'",
                    path, lineno);
        }
        if (strncmp(hash, "sha256:", 7) || strlen(hash) != 7 + 64)
            project_error("%s:%d: invalid hash", path, lineno);
        SlPkgPin *pin = find_pin(p, name);
        if (!pin) {
            if (!git)
                project_error("%s:%d: lock entry '%s' is not in slang.project",
                              path, lineno, name);
            pin = add_pin(p, name, git, tag, dir);
        } else if (git && (strcmp(pin->git, git) || strcmp(pin->tag, tag) ||
                           strcmp(dir_of(pin), dir ? dir : ""))) {
            project_error("%s:%d: lock for '%s' disagrees with slang.project",
                          path, lineno, name);
        }
        if (pin->hash)
            project_error("%s:%d: duplicate lock entry '%s'", path, lineno,
                          name);
        pin->hash = xstrdup(hash);
    }
}

SlProject *project_load(const char *root) {
    SlProject *p = (SlProject *)xmalloc(sizeof(SlProject));
    memset(p, 0, sizeof(SlProject));
    p->root = xstrdup(root);
    char *proj = join2(root, "slang.project");
    parse_project_file(p, read_entire_file(proj), proj);
    /* A package's README often shows only its `pkg` line; say what else
     * the file needs rather than just that something is missing. */
    if (!p->name || !p->version)
        project_error("%s: missing the %s; a project file needs both, "
                      "e.g.\n  name app\n  version 0.1.0\n"
                      "(slangc new <dir> writes them)",
                      proj,
                      !p->name && !p->version ? "name and version lines"
                      : !p->name              ? "name line"
                                              : "version line");
    char *lock = join2(root, "slang.lock");
    if (access(lock, R_OK) == 0)
        parse_lock_file(p, read_entire_file(lock), lock);
    return p;
}

static char *cache_root(void) {
    const char *env = getenv("SLANG_CACHE");
    if (env && env[0])
        return xstrdup(env);
    const char *home = getenv("HOME");
    if (!home || !home[0])
        project_error("HOME is unset; set SLANG_CACHE");
    return join2(home, ".cache/slang");
}

/* The real path of the cache's pkg directory, or NULL when there is none.
 * Unlike cache_root this is never an error: the loader asks it about
 * imports that have nothing to do with a fetched package. */
static char *cache_pkg_real(void) {
    const char *env = getenv("SLANG_CACHE");
    char *dir;
    if (env && env[0]) {
        dir = join2(env, "pkg");
    } else {
        const char *home = getenv("HOME");
        if (!home || !home[0])
            return NULL;
        dir = join2(home, ".cache/slang/pkg");
    }
    char real[PATH_MAX];
    return realpath(dir, real) ? xstrdup(real) : NULL;
}

/* Is `entry` a fetched package's root, pkg/<name>/<hash>/ in the cache? */
static int is_fetched_root(const char *entry) {
    char *pkgs = cache_pkg_real();
    if (!pkgs)
        return 0;
    size_t n = strlen(pkgs);
    if (strncmp(entry, pkgs, n) || entry[n] != '/')
        return 0;
    const char *slash = strchr(entry + n + 1, '/');
    return slash && slash != entry + n + 1 && slash[1] && !strchr(slash + 1, '/');
}

/* The same check runs in two places. In a fetched package the excluded
 * directory is absent, so the import would fall through to a native,
 * stdlib or pinned package of the same name. In the author's own tree the
 * directory is still there and the import works -- which is exactly why
 * it is checked there too: the author learns that consumers' builds will
 * break before tagging, not after (the check Cargo makes by building a
 * crate before `cargo publish`). */
const char *project_excluded_import(const char *from_dir, const char *ipath,
                                    const char **pkg_name, int *fetched) {
    char *entry = project_find_root(from_dir);
    if (!entry)
        return NULL;
    SlProject *m = read_package_manifest(entry);
    if (!m || m->nexcludes == 0)
        return NULL;

    /* The excluded directory is absent, so realpath cannot resolve the
     * import; normalise it lexically against the entry instead. `from`
     * starts with `entry`, which project_find_root found by walking up
     * from it. */
    char from[PATH_MAX];
    if (!realpath(from_dir, from))
        return NULL;
    /* Code in an excluded directory (a benchmark, a test program) never
     * reaches a consumer, so what it imports is its own business. */
    const char *frel = from + strlen(entry);
    while (*frel == '/')
        frel++;
    if (*frel && excluding(m, frel))
        return NULL;
    char *path = xasprintf("%s/%s", from + strlen(entry), ipath);
    char *rel = (char *)xmalloc(strlen(path) + 1);
    size_t len = 0;
    char *save = NULL;
    for (char *seg = strtok_r(path, "/", &save); seg;
         seg = strtok_r(NULL, "/", &save)) {
        if (!strcmp(seg, "."))
            continue;
        if (!strcmp(seg, "..")) {
            if (len == 0)
                return NULL; /* leaves the package: not its exclude */
            while (len > 0 && rel[len - 1] != '/')
                len--;
            if (len > 0)
                len--;
            continue;
        }
        if (len > 0)
            rel[len++] = '/';
        size_t sl = strlen(seg);
        memcpy(rel + len, seg, sl);
        len += sl;
    }
    rel[len] = '\0';
    const char *ex = excluding(m, rel);
    if (ex && pkg_name)
        *pkg_name = m->name ? m->name : entry;
    if (ex && fetched)
        *fetched = is_fetched_root(entry);
    return ex;
}

/* The cache's `sub` directory, created if needed, or NULL when there is no
 * cache to use (HOME and SLANG_CACHE unset) or it cannot be created. For
 * caches a build can do without, unlike cache_root, which is an error. */
char *project_cache_subdir(const char *sub) {
    const char *env = getenv("SLANG_CACHE");
    char *dir;
    if (env && env[0]) {
        dir = xasprintf("%s/%s", env, sub);
    } else {
        const char *home = getenv("HOME");
        if (!home || !home[0])
            return NULL;
        dir = xasprintf("%s/.cache/slang/%s", home, sub);
    }
    char *buf = xstrdup(dir);
    for (char *p = buf + 1; *p; p++) {
        if (*p != '/')
            continue;
        *p = '\0';
        if (mkdir(buf, 0755) != 0 && errno != EEXIST)
            return NULL;
        *p = '/';
    }
    if (mkdir(buf, 0755) != 0 && errno != EEXIST)
        return NULL;
    return dir;
}

static void mkdir_p(const char *path) {
    char *buf = xstrdup(path);
    for (char *p = buf + 1; *p; p++) {
        if (*p != '/')
            continue;
        *p = '\0';
        if (mkdir(buf, 0755) != 0 && errno != EEXIST)
            project_error("cannot create directory '%s'", buf);
        *p = '/';
    }
    if (mkdir(buf, 0755) != 0 && errno != EEXIST)
        project_error("cannot create directory '%s'", buf);
}

char *project_pkg_dir(const SlPkgPin *pin) {
    char *cached = project_cache_dir(pin);
    if (!pin->dir)
        return cached;
    return join2(cached, pin->dir);
}

char *project_cache_dir(const SlPkgPin *pin) {
    if (!pin->hash)
        return NULL;
    return xasprintf("%s/pkg/%s/%s", cache_root(), pin->name, pin->hash);
}

#ifndef __APPLE__
static const uint32_t SHA_K[64] = {
    0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1,
    0x923f82a4, 0xab1c5ed5, 0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3,
    0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174, 0xe49b69c1, 0xefbe4786,
    0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
    0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147,
    0x06ca6351, 0x14292967, 0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13,
    0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85, 0xa2bfe8a1, 0xa81a664b,
    0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
    0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a,
    0x5b9cca4f, 0x682e6ff3, 0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208,
    0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2};

static uint32_t rotr(uint32_t x, int n) { return (x >> n) | (x << (32 - n)); }

static void sha_block(SlSha256 *c, const unsigned char *p) {
    uint32_t w[64];
    for (int i = 0; i < 16; i++)
        w[i] = ((uint32_t)p[i * 4] << 24) | ((uint32_t)p[i * 4 + 1] << 16) |
               ((uint32_t)p[i * 4 + 2] << 8) | (uint32_t)p[i * 4 + 3];
    for (int i = 16; i < 64; i++) {
        uint32_t s0 = rotr(w[i - 15], 7) ^ rotr(w[i - 15], 18) ^ (w[i - 15] >> 3);
        uint32_t s1 = rotr(w[i - 2], 17) ^ rotr(w[i - 2], 19) ^ (w[i - 2] >> 10);
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    uint32_t a = c->s[0], b = c->s[1], d = c->s[3], e = c->s[4], f = c->s[5],
             g = c->s[6], h = c->s[7], cc = c->s[2];
    for (int i = 0; i < 64; i++) {
        uint32_t S1 = rotr(e, 6) ^ rotr(e, 11) ^ rotr(e, 25);
        uint32_t ch = (e & f) ^ ((~e) & g);
        uint32_t t1 = h + S1 + ch + SHA_K[i] + w[i];
        uint32_t S0 = rotr(a, 2) ^ rotr(a, 13) ^ rotr(a, 22);
        uint32_t maj = (a & b) ^ (a & cc) ^ (b & cc);
        uint32_t t2 = S0 + maj;
        h = g;
        g = f;
        f = e;
        e = d + t1;
        d = cc;
        cc = b;
        b = a;
        a = t1 + t2;
    }
    c->s[0] += a;
    c->s[1] += b;
    c->s[2] += cc;
    c->s[3] += d;
    c->s[4] += e;
    c->s[5] += f;
    c->s[6] += g;
    c->s[7] += h;
}
#endif

void project_sha256_init(SlSha256 *c) {
#ifdef __APPLE__
    CC_SHA256_Init(&c->ctx);
#else
    c->s[0] = 0x6a09e667;
    c->s[1] = 0xbb67ae85;
    c->s[2] = 0x3c6ef372;
    c->s[3] = 0xa54ff53a;
    c->s[4] = 0x510e527f;
    c->s[5] = 0x9b05688c;
    c->s[6] = 0x1f83d9ab;
    c->s[7] = 0x5be0cd19;
    c->bits = 0;
    c->n = 0;
#endif
}

void project_sha256_update(SlSha256 *c, const void *data, size_t len) {
#ifdef __APPLE__
    const unsigned char *p = (const unsigned char *)data;
    while (len > 0) {
        size_t chunk = len > 0x40000000u ? 0x40000000u : len;
        CC_SHA256_Update(&c->ctx, p, (CC_LONG)chunk);
        p += chunk;
        len -= chunk;
    }
#else
    const unsigned char *p = (const unsigned char *)data;
    c->bits += (uint64_t)len * 8;
    while (len) {
        size_t take = 64 - c->n;
        if (take > len)
            take = len;
        memcpy(c->buf + c->n, p, take);
        c->n += take;
        p += take;
        len -= take;
        if (c->n == 64) {
            sha_block(c, c->buf);
            c->n = 0;
        }
    }
#endif
}

static void sha256_final_raw(SlSha256 *c, unsigned char out[32]) {
#ifdef __APPLE__
    CC_SHA256_Final(out, &c->ctx);
#else
    c->buf[c->n++] = 0x80;
    if (c->n > 56) {
        while (c->n < 64)
            c->buf[c->n++] = 0;
        sha_block(c, c->buf);
        c->n = 0;
    }
    while (c->n < 56)
        c->buf[c->n++] = 0;
    for (int i = 7; i >= 0; i--)
        c->buf[c->n++] = (unsigned char)(c->bits >> (i * 8));
    sha_block(c, c->buf);
    for (int i = 0; i < 8; i++) {
        out[i * 4] = (unsigned char)(c->s[i] >> 24);
        out[i * 4 + 1] = (unsigned char)(c->s[i] >> 16);
        out[i * 4 + 2] = (unsigned char)(c->s[i] >> 8);
        out[i * 4 + 3] = (unsigned char)c->s[i];
    }
#endif
}

static char *sha_hex(const unsigned char d[32]) {
    static const char *h = "0123456789abcdef";
    char *s = (char *)xmalloc(7 + 64 + 1);
    memcpy(s, "sha256:", 7);
    for (int i = 0; i < 32; i++) {
        s[7 + i * 2] = h[d[i] >> 4];
        s[7 + i * 2 + 1] = h[d[i] & 15];
    }
    s[7 + 64] = '\0';
    return s;
}

char *project_sha256_final_hex(SlSha256 *c) {
    static const char *h = "0123456789abcdef";
    unsigned char d[32];
    sha256_final_raw(c, d);
    char *s = (char *)xmalloc(65);
    for (int i = 0; i < 32; i++) {
        s[i * 2] = h[d[i] >> 4];
        s[i * 2 + 1] = h[d[i] & 15];
    }
    s[64] = '\0';
    return s;
}

char *project_sha256_hex(const void *data, size_t len) {
    SlSha256 ctx;
    project_sha256_init(&ctx);
    project_sha256_update(&ctx, data, len);
    return project_sha256_final_hex(&ctx);
}

static int cmp_str(const void *a, const void *b) {
    return strcmp(*(const char *const *)a, *(const char *const *)b);
}

static void collect_files(const char *root, const char *rel, char ***paths,
                          int *n, int *cap) {
    char *dir = rel[0] ? join2(root, rel) : xstrdup(root);
    DIR *dp = opendir(dir);
    if (!dp)
        project_error("cannot open '%s'", dir);
    struct dirent *ent;
    while ((ent = readdir(dp)) != NULL) {
        if (!strcmp(ent->d_name, ".") || !strcmp(ent->d_name, "..") ||
            !strcmp(ent->d_name, ".git"))
            continue;
        char *child = rel[0] ? join2(rel, ent->d_name) : xstrdup(ent->d_name);
        char *full = join2(root, child);
        struct stat st;
        if (stat(full, &st) != 0)
            project_error("cannot stat '%s'", full);
        if (S_ISDIR(st.st_mode))
            collect_files(root, child, paths, n, cap);
        else if (S_ISREG(st.st_mode)) {
            if (*n == *cap) {
                *cap = *cap ? *cap * 2 : 16;
                *paths = (char **)xrealloc(*paths, (size_t)*cap * sizeof(char *));
            }
            (*paths)[(*n)++] = child;
        }
    }
    closedir(dp);
}

char *project_tree_hash(const char *dir) {
    char **paths = NULL;
    int n = 0, cap = 0;
    collect_files(dir, "", &paths, &n, &cap);
    qsort(paths, (size_t)n, sizeof(char *), cmp_str);
    SlSha256 ctx;
    project_sha256_init(&ctx);
    for (int i = 0; i < n; i++) {
        project_sha256_update(&ctx, paths[i], strlen(paths[i]));
        project_sha256_update(&ctx, "", 1);
        char *full = join2(dir, paths[i]);
        FILE *f = fopen(full, "rb");
        if (!f)
            project_error("cannot read '%s'", full);
        if (fseek(f, 0, SEEK_END) != 0)
            project_error("cannot read '%s'", full);
        long sz = ftell(f);
        if (sz < 0)
            project_error("cannot read '%s'", full);
        rewind(f);
        unsigned char be[8];
        uint64_t u = (uint64_t)sz;
        for (int b = 7; b >= 0; b--) {
            be[b] = (unsigned char)u;
            u >>= 8;
        }
        project_sha256_update(&ctx, be, 8);
        char buf[4096];
        size_t r;
        while ((r = fread(buf, 1, sizeof(buf), f)) > 0)
            project_sha256_update(&ctx, buf, r);
        fclose(f);
    }
    unsigned char dig[32];
    sha256_final_raw(&ctx, dig);
    return sha_hex(dig);
}

/* Git's own rule (url_is_local_not_ssh): a URL has a scheme, or is
 * scp-like `host:path` with the colon before any slash. `/srv/repo:v1`
 * and `./a:b` are local paths, which ignore --depth and --filter. */
static int is_git_remote_url(const char *url) {
    if (strstr(url, "://"))
        return 1;
    const char *colon = strchr(url, ':');
    const char *slash = strchr(url, '/');
    return colon && (!slash || colon < slash);
}

static void rm_rf(const char *path);

static int run_git_clone_once(const char *url, const char *tag,
                              const char *dest, int partial) {
    pid_t pid = fork();
    if (pid < 0)
        return -1;
    if (pid == 0) {
        if (is_git_remote_url(url) && partial) {
            execlp("git", "git", "-c", "advice.detachedHead=false", "clone",
                   "--quiet", "--depth", "1", "--filter=blob:none", "--sparse",
                   "--branch", tag, "--", url, dest, (char *)NULL);
        } else if (is_git_remote_url(url)) {
            execlp("git", "git", "-c", "advice.detachedHead=false", "clone",
                   "--quiet", "--depth", "1", "--sparse", "--branch", tag,
                   "--", url, dest, (char *)NULL);
        } else {
            /* Local-path clones ignore --depth and --filter. Sparse checkout
             * still keeps the cached tree small, and skipping those flags
             * avoids Git's warning for every local test fixture. */
            execlp("git", "git", "-c", "advice.detachedHead=false", "clone",
                   "--quiet", "--sparse", "--branch", tag, "--", url, dest,
                   (char *)NULL);
        }
        _exit(127);
    }
    int st = 0;
    if (waitpid(pid, &st, 0) < 0)
        return -1;
    if (WIFEXITED(st) && WEXITSTATUS(st) == 0)
        return 0;
    return -1;
}

static int run_git_clone(const char *url, const char *tag, const char *dest) {
    int remote = is_git_remote_url(url);
    if (run_git_clone_once(url, tag, dest, remote) == 0)
        return 0;
    if (!remote)
        return -1;
    /* Some servers reject the partial-clone filter instead of ignoring it.
     * Remove any incomplete worktree and retry as a shallow sparse clone; the
     * caller still applies the package's exclusions before hashing it. */
    rm_rf(dest);
    return run_git_clone_once(url, tag, dest, 0);
}

static int run_git_sparse_checkout(const char *dest, const SlProject *meta) {
    pid_t pid = fork();
    if (pid < 0)
        return -1;
    if (pid == 0) {
        if (!meta || meta->nexcludes == 0) {
            execlp("git", "git", "-C", dest, "sparse-checkout", "disable",
                   (char *)NULL);
            _exit(127);
        }
        size_t argc = (size_t)8 + (size_t)meta->nexcludes;
        char **argv = (char **)calloc(argc, sizeof(char *));
        if (!argv)
            _exit(127);
        argv[0] = (char *)"git";
        argv[1] = (char *)"-C";
        argv[2] = (char *)dest;
        argv[3] = (char *)"sparse-checkout";
        argv[4] = (char *)"set";
        argv[5] = (char *)"--no-cone";
        argv[6] = (char *)"/*";
        for (int i = 0; i < meta->nexcludes; i++)
            argv[7 + i] = xasprintf("!/%s/", meta->excludes[i]);
        argv[7 + meta->nexcludes] = NULL;
        execvp("git", argv);
        _exit(127);
    }
    int st = 0;
    if (waitpid(pid, &st, 0) < 0)
        return -1;
    if (WIFEXITED(st) && WEXITSTATUS(st) == 0)
        return 0;
    return -1;
}

static void rm_rf(const char *path) {
    DIR *dp = opendir(path);
    if (!dp) {
        unlink(path);
        return;
    }
    struct dirent *ent;
    while ((ent = readdir(dp)) != NULL) {
        if (!strcmp(ent->d_name, ".") || !strcmp(ent->d_name, ".."))
            continue;
        char *child = join2(path, ent->d_name);
        struct stat st;
        if (lstat(child, &st) == 0 && S_ISDIR(st.st_mode))
            rm_rf(child);
        else
            unlink(child);
    }
    closedir(dp);
    rmdir(path);
}

static int cmp_pin(const void *a, const void *b) {
    return strcmp(((const SlPkgPin *)a)->name, ((const SlPkgPin *)b)->name);
}

static void write_lock(SlProject *p) {
    SlPkgPin *ord = (SlPkgPin *)xmalloc((size_t)p->npins * sizeof(SlPkgPin));
    memcpy(ord, p->pins, (size_t)p->npins * sizeof(SlPkgPin));
    qsort(ord, (size_t)p->npins, sizeof(SlPkgPin), cmp_pin);
    char *path = join2(p->root, "slang.lock");
    FILE *f = fopen(path, "wb");
    if (!f)
        project_error("cannot write '%s'", path);
    for (int i = 0; i < p->npins; i++) {
        if (!ord[i].hash)
            project_error("package '%s' has no hash after get", ord[i].name);
        if (ord[i].dir)
            fprintf(f, "%s %s git %s tag %s dir %s\n", ord[i].name,
                    ord[i].hash, ord[i].git, ord[i].tag, ord[i].dir);
        else
            fprintf(f, "%s %s git %s tag %s\n", ord[i].name, ord[i].hash,
                    ord[i].git, ord[i].tag);
    }
    fclose(f);
}

/* <cache>/pkg/<name>/<tag> -> sha256:<hex>, and the path a person (or
 * an agent) can actually type. The content-addressed directory name is 71
 * characters of hex; in the agent benchmark (bench/agent) a model spent
 * ten turns retyping it, dropping characters and blaming the colon. The
 * link is a convenience only: builds still resolve through slang.lock's
 * hash, so a moved tag can never change what compiles. */
static char *link_by_tag(const char *root, const SlPkgPin *pin) {
    if (!pin->tag || !pin->tag[0] || pin->tag[0] == '.' ||
        !strncmp(pin->tag, "sha256:", 7))
        return NULL;
    char *tag = xstrdup(pin->tag);
    for (char *c = tag; *c; c++)
        if (*c == '/' || *c == '\\')
            *c = '_';
    char *link = xasprintf("%s/pkg/%s/%s", root, pin->name, tag);
    struct stat st;
    if (lstat(link, &st) == 0) {
        if (!S_ISLNK(st.st_mode))
            return NULL; /* something real is there; leave it alone */
        unlink(link);
    }
    if (symlink(pin->hash, link) != 0)
        return NULL;
    return pin->dir ? join2(link, pin->dir) : link;
}

static void say_where(const char *root, const SlPkgPin *pin) {
    char *at = link_by_tag(root, pin);
    if (!at)
        at = project_pkg_dir(pin);
    printf("%s %s: %s\n", pin->name, pin->tag ? pin->tag : "", at);
}

void project_get(SlProject *p) {
    char *root = cache_root();
    for (int i = 0; i < p->npins; i++) {
        SlPkgPin *pin = &p->pins[i];
        char *have = pin->hash ? project_cache_dir(pin) : NULL;
        if (have && project_is_dir(have) &&
            !strcmp(project_tree_hash(have), pin->hash)) {
            ingest_dep_project(p, have);
            say_where(root, pin);
            continue;
        }
        char *tmp = xasprintf("%s/pkg/%s/.tmp", root, pin->name);
        mkdir_p(xasprintf("%s/pkg/%s", root, pin->name));
        rm_rf(tmp);
        if (run_git_clone(pin->git, pin->tag, tmp) != 0)
            project_error("git clone failed for '%s' (%s @ %s)", pin->name,
                          pin->git, pin->tag);
        SlProject *meta = read_package_manifest(tmp);
        if (meta && pin->dir && excluding(meta, pin->dir))
            project_error("package '%s' selects dir '%s', but its "
                          "manifest excludes that directory",
                          pin->name, pin->dir);
        if (run_git_sparse_checkout(tmp, meta) != 0)
            project_error("git sparse checkout failed for '%s' (%s @ %s)",
                          pin->name, pin->git, pin->tag);
        /* The cache is an immutable source snapshot, not a Git worktree. Its
         * lock hash already covers source files only, and retaining .git would
         * keep excluded blobs on disk when a remote ignores partial-clone. */
        rm_rf(join2(tmp, ".git"));
        char *h = project_tree_hash(tmp);
        pin->hash = h;
        char *final = project_cache_dir(pin);
        if (project_is_dir(final))
            rm_rf(tmp);
        else if (rename(tmp, final) != 0)
            project_error("cannot store package '%s' in cache", pin->name);
        ingest_dep_project(p, final);
        say_where(root, pin);
    }
    write_lock(p);
}
