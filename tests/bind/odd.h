/* What a header can hold, with a slang spelling and without. */
#ifndef ODD_H
#define ODD_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

#define ODD_LIMIT (1 << 4)
#define ODD_MASK 0xffu
#define ODD_NEG (-3L)
#define ODD_NAME "odd"
#define ODD_RATIO 1.5
#define ODD_CHAR 'a'
#define ODD_CALL(x) ((x) + 1)
#define ODD_STMT do { } while (0)
#define ODD_VAR odd_global
#define ODD_HUGE 0xffffffffffffffffULL
#define odd_alias odd_sum

enum odd_mode { ODD_READ = 1, ODD_WRITE, ODD_BOTH = ODD_READ | ODD_WRITE };
typedef struct odd_db odd_db;
extern int odd_global;

typedef struct odd_node {
    struct odd_node *next;
    int64_t in;
    char tag[ODD_LIMIT / 2];
    union { double d; int i[4]; } u;
    enum odd_mode mode;
} odd_node;

struct odd { short a; unsigned char b; };
struct odd_bits { unsigned a : 3; };
struct __attribute__((packed)) odd_packed { char c; int n; };
struct odd_tail { int n; char data[]; };
struct odd_inner { int a; struct { int x; } in; struct odd one; struct odd many[2]; };

typedef int (*odd_cmp)(const char *a, const void *b, size_t n);

int odd(struct odd *o);
odd_db *odd_open(const char *path, enum odd_mode mode, char **err);
const char *odd_error(odd_db *db);
char *odd_copy(const char *s);
size_t odd_sort(int *items, size_t n, odd_cmp fn);
void odd_len(odd_node *node, struct odd_bits *bits, struct odd_packed *p, char *buf);
struct odd odd_make(int type, unsigned char);
struct odd_packed odd_pack(void);
bool odd_flag(float f, double, uint64_t big, long l, ssize_t s);
int odd_log(const char *fmt, ...);
long double odd_long(void);
void println(int n);
void odd_each(void (*fn)(void *, ...), void *ctx);
void odd_hex(const unsigned char *md, int8_t t, const uint32_t words[4]);
int odd_sum(struct odd_inner in);
static inline int odd_inline(int a) { return a; }
#endif
