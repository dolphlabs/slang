// A panic in a function that returns no result: C has no way to hear of it.
link "./host.c";
extern fn host_call() -> i32;
extern fn no_error(n: i32) -> i32 { panic("no way to say so"); }
println(host_call());
println("not reached");
