// 'include' checks these against the header. The fields and functions here
// are right; tests/fail_include_* are not.
import "c";
include "./shapes.h";
include "string.h";
link "./shapes.c";
link "m";

extern struct Point { x: float, y: float }
extern struct Shape {
    name: [u8; 16],
    at: [Point; 2],
    id: u64,
    color: u32,
    small: u16,
    tiny: i8,
    on: bool,
    u: [u8; 4],
    done: extern fn(rawptr, i32),
    label: rawptr,
    private: rawptr `c:"priv"`,
}
extern struct Raw `c:"struct raw"` { code: i32 `c:"raw_code"`, s: i16 }

extern fn shapes_each(shapes: ptr[Shape], n: int,
                      visit: extern fn(ptr[Shape], rawptr) -> i32, ctx: rawptr) -> i32;
extern fn point_len(p: Point) -> float;
extern fn point_scale(p: ptr[Point], by: float) -> ptr[Point];
extern fn ticks() -> int;
extern fn ticks_twice(t: i64) -> i64;
extern fn shape_set(s: ptr[Shape], name: str, c: u32, on: bool);
extern fn shape_done(s: ptr[Shape]) -> extern fn(rawptr, i32);
extern fn raw_sum(r: Raw) -> i32;
extern fn shape_log(fmt: str) -> i32;
extern fn shape_bytes(data: rawptr, n: int, out: rawptr) -> int;
extern fn strlen(s: str) -> int;

fn visit(s: ptr[Shape], ctx: rawptr) -> i32 {
    unsafe { return s.tiny as i32; }
}

println(point_len(Point { x: 3.0, y: 4.0 }));
let s: Shape = c.zero();
shape_set(&mut s, "box", 5, true);
println(s.id);
println(s.color);
println(s.on);
println(s.at[1].y);
println(s.name[2]);
println(shapes_each(&mut s, 1, visit, nullptr));
println(ticks_twice(21));
println(ticks());
println(raw_sum(Raw { code: 40, s: 2 }));
println(shape_log("four"));
println(shape_bytes(bytes_ptr(b"ab"), 2, nullptr));
println(strlen("hello"));
