// Another package's own idea of the same C struct and function.
pub extern struct Point { x: f32, y: f32 }
extern fn sl_ffi_pt_swap(p: Point) -> Point;
pub fn swapped(x: f32, y: f32) -> Point { return sl_ffi_pt_swap(Point { x: x, y: y }); }
