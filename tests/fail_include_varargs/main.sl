// On an Apple chip the number would not reach printf.
include "stdio.h";
extern fn printf(f: str, n: i32) -> i32;
println(printf("%d", 1));
