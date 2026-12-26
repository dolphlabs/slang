// link "./file.c" compiles a package's own C file with the program. Each
// path is relative to the package that names it.
link "./answer.c";
import "shape";

extern fn shim_answer() -> i32;
println(shim_answer());
let s = shape.scaled(shape.Size { w: 1.0, h: 2.0 });
println("${s.w} ${s.h} ${shape.diagonal(shape.Size { w: 3.0, h: 4.0 })}");
