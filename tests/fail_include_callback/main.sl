include "stdlib.h";
extern fn qsort(base: rawptr, n: int, size: int, cmp: extern fn(rawptr) -> i32);
qsort(nullptr, 0, 1, nullptr);
