/* Declarations written the many ways headers write them. */
#ifndef SHAPES_H
#define SHAPES_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define API __attribute__((visibility("default")))
#define SHAPE_NAME 8

typedef enum { RED, GREEN = 5, BLUE } Color;
typedef struct point { double x, y; } Point, *PointPtr;

typedef struct {
    char name[SHAPE_NAME * 2];
    Point at[2];
    long unsigned int id;
    Color color;
    unsigned short int small;
    signed char tiny;
    _Bool on;
    union { int32_t code; float ratio; } u;
    void (*done)(void *ctx, int code);
    const char *const label;
    struct shape_priv *priv;
} Shape;

struct raw { union { int a; float b; }; short s; };
#define raw_code a

typedef int (*visit_fn)(const Shape *, void *ctx);
typedef long long ticks_t;

API extern int shapes_each(const Shape shapes[], size_t n, visit_fn visit,
                           void *ctx);
double (point_len)(Point p);
API Point *point_scale(PointPtr p, double by) __attribute__((nonnull(1)));
ticks_t ticks(void), ticks_twice(ticks_t t);
void shape_set(Shape *s, const char *name, Color c, bool on);
void (*shape_done(const Shape *s))(void *, int);
static inline int shapes_unused(int a) { return a ? a : 1; }
int raw_sum(struct raw r);
int shape_log(const char *fmt, ...);
size_t shape_bytes(const uint8_t *data, size_t n, char *);
#endif
