#include "scale.h"
#include <stdint.h>

typedef struct { double w, h; } size2;

size2 shim_scale(size2 s) { return (size2){s.w * SCALE, s.h * SCALE}; }
double shim_diagonal(size2 s) { return hypot(s.w, s.h); }
