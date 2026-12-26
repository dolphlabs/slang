link "./csrc/shape.c";
pub extern struct Size { w: float, h: float }
extern fn shim_scale(s: Size) -> Size;
extern fn shim_diagonal(s: Size) -> float;
pub fn scaled(s: Size) -> Size { return shim_scale(s); }
pub fn diagonal(s: Size) -> float { return shim_diagonal(s); }
