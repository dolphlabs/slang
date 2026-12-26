#ifndef SLANG_CHEADER_H
#define SLANG_CHEADER_H

/* Reading C headers: the declarations in them, by parsing what `cc -E`
 * prints, and facts only the compiler knows (sizes, offsets, values), by
 * having it write them into an object file. Nothing is run, so this works
 * for a target other than the machine slangc is on. */

typedef enum { CT_NAME, CT_PTR, CT_ARRAY, CT_FN } CTypeKind;

typedef struct CType {
    CTypeKind kind;
    char *name; /* CT_NAME: "unsigned int", "size_t", "struct tm" */
    char *spell; /* CT_NAME: how to write one that has no name */
    int is_const;
    struct CType *of; /* what it points to, holds or returns */
    char *len;        /* CT_ARRAY: as written, "" for [] */
    struct CType **params;
    char **pnames; /* NULL where the header gives none */
    int nparams;
    int variadic;
} CType;

typedef struct {
    char *name; /* NULL: an unnamed struct or union inside */
    CType *type;
    int bits; /* a bitfield */
} CField;

typedef struct {
    char *name; /* "struct tm"; "struct @3" when it has no tag */
    char *alias; /* a typedef that names it, or NULL */
    CField *fields;
    int nfields;
    const char *file;
} CStruct;

typedef struct {
    char *name;
    CType *type;
    char *text; /* a macro's body; an enum constant's enum, or NULL */
    const char *file;
    int is_static; /* a static function: no symbol to link to */
} CDecl;

typedef struct {
    CDecl *items;
    int n, cap;
} CDecls;

typedef struct {
    CDecls fns, typedefs, enumerators, macros, enums;
    CStruct *structs;
    int nstructs;
    const char *first_file; /* the path of the first header read */
    const char **uses; /* and of those it includes itself */
    int nuses;
} CHeader;

/* The command that runs the C compiler, with any --target and sysroot. */
extern const char *cheader_cc;

/* Parses what `includes` (whole #include lines) brings in. NULL when the
 * compiler rejects it, with what it said in *said. */
CHeader *cheader_read(const char *includes, char **said);

CDecl *cdecls_find(CDecls *d, const char *name);
CStruct *cheader_struct(CHeader *h, const char *name);

/* `t` with its typedefs followed. */
CType *ctype_resolve(CHeader *h, CType *t);

/* A parameter of a type that names an array is a pointer to its elements. */
CType *ctype_param(CHeader *h, CType *t);

/* Declares `inner` as `t` in C: ("(*%s)(int)"..). inner "" gives the bare
 * type. */
char *ctype_text(CHeader *h, CType *t, const char *inner);

/* Questions for the compiler. Each is a C constant expression from 0 to
 * 2^64-1; a negative one is read back through (long long). */
typedef struct {
    char **exprs;
    int *failed; /* the compiler rejected this one */
    int *known;  /* and this one has its answer */
    unsigned long long *vals;
    int n, cap;
    int asked; /* answers are in */
} CFacts;

/* The answer, or 0 before cfacts_ask, when the question is only noted. */
unsigned long long cfact(CFacts *f, const char *expr);

/* Has the compiler answer. A question it rejects is marked in `failed`, and
 * the others are asked again. Returns 0, with *said, when it fails over
 * something else. */
int cfacts_ask(CFacts *f, const char *includes, char **said);

#endif
