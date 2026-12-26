include "unistd.h";
extern fn write(fd: i32, data: bytes, n: int) -> int;
println(write(1, b"hi", 2));
