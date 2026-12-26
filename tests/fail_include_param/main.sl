include "string.h";
extern fn strncmp(a: str, b: str, n: i32) -> i32;
println(strncmp("ab", "ac", 1));
