#ifndef SLANG_CODEGEN_H
#define SLANG_CODEGEN_H

#include "ast.h"
#include "common.h"
#include "loader.h"

/* Translates a set of packages into a complete, self-contained C
 * source program appended to `out`. pkgs[main_index] is the entry
 * package whose top-level statements become main(). *out_want_tls is
 * set to 1 if the program uses any net.tls_* function (so the driver
 * knows to link OpenSSL), 0 otherwise. *out_want_dns is set to 1 when
 * an SRV/TXT resolver is used (so the driver links the system resolver).
 * *out_want_crypto is set to 1
 * if the program imports crypto (needs -lcrypto), 0 otherwise.
 * *out_want_compress is set to 1 if the program imports compress
 * (needs -lz). *out_want_sql is set to 1 if the program imports sql (needs
 * -lsqlite3), 0 otherwise. Exits with a diagnostic on semantic
 * errors. */
void codegen_program(Package *pkgs, int npkgs, int main_index,
                     StrBuf *out, int *out_want_tls, int *out_want_dns,
                     int *out_want_crypto,
                     int *out_want_sql, int *out_want_compress,
                     int *out_want_fswatch);

/* Sharded local --dev codegen output: one shared header (`common_h`,
 * included/prepended to each unit) and `nunits` independent C translation
 * units in `units[]`, linked together with the cached `<cache>/rt/<hash>.o`
 * runtime object. Single-unit programs (nunits == 1) compile+link directly
 * without populating `<cache>/obj`. */
typedef struct {
    StrBuf common_h;
    StrBuf *units;
    int nunits;
    int units_cap;
} DevUnits;

void codegen_program_dev_units(Package *pkgs, int npkgs, int main_index,
                               StrBuf *rt_out, DevUnits *units_out,
                               int *out_want_tls, int *out_want_dns,
                               int *out_want_crypto,
                               int *out_want_sql, int *out_want_compress,
                               int *out_want_fswatch);
void dev_units_free(DevUnits *du);

/* Frame guards. A slang function, or a generated codec (json, pg rows,
 * inspect), whose C frame turns out to be large is emitted as a noinline
 * body behind a thin wrapper that reserves stack before the body's frame is
 * allocated (see sl_rt_stack_reserve). The driver
 * measures frames with the C compiler, so it cannot know them until a first
 * compile: it sets the guards, regenerates, and compiles again.
 *
 * `symbols` are C function names as codegen_function_symbols reports them;
 * `frames` the measured frame size in bytes of each. */
void codegen_set_frame_guards(const char *const *symbols, const int *frames,
                              int n);

/* The C names of every function the last codegen_program emitted that can
 * take a guard -- slang functions and generated codecs -- and the way the
 * driver tells their frame diagnostics from a runtime function's. */
const char *const *codegen_function_symbols(int *n);

/* --mem-verify: count live RC blocks and check none are left at exit.
 * Reference counting is the only memory mode. */
/* --lib: build a library of this name instead of a program. Its header is
 * codegen_lib_header, after the C is generated. */
void codegen_set_lib(const char *name);
const char *codegen_lib(void);
const char *codegen_lib_header(void);

/* --warn-races: 0 off, 1 the program and its packages, 2 the standard
 * library too. */
void codegen_set_warn_races(int level);

void codegen_set_mem_verify(int verify);
int  codegen_get_mem_verify(void);

#endif /* SLANG_CODEGEN_H */
