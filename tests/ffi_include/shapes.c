#include "shapes.h"
#include <math.h>
#include <string.h>
int shapes_each(const Shape shapes[], size_t n, visit_fn visit, void *ctx) {
    int s = 0;
    for (size_t i = 0; i < n; i++)
        s += visit(&shapes[i], ctx);
    return s;
}
double(point_len)(Point p) { return sqrt(p.x * p.x + p.y * p.y); }
Point *point_scale(PointPtr p, double by) {
    p->x *= by;
    p->y *= by;
    return p;
}
ticks_t ticks(void) { return 7; }
ticks_t ticks_twice(ticks_t t) { return t * 2; }
static void done(void *ctx, int code) { *(int *)ctx = code; }
void shape_set(Shape *s, const char *name, Color c, bool on) {
    memset(s, 0, sizeof *s);
    strncpy(s->name, name, sizeof s->name - 1);
    s->at[1].y = 2.5;
    s->id = 99;
    s->color = c;
    s->on = on;
    s->tiny = -3;
    s->done = done;
}
void (*shape_done(const Shape *s))(void *, int) { return s->done; }
int raw_sum(struct raw r) { return r.a + r.s; }
int shape_log(const char *fmt, ...) { return (int)strlen(fmt); }
size_t shape_bytes(const uint8_t *data, size_t n, char *out) {
    (void)out;
    return data[n - 1];
}
