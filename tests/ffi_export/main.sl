// An 'extern fn' with a body is a C function: C in this program calls it by
// name, on the worker that is calling C and from a thread of C's own.
link "./host.c";
extern fn host_run(n: i32) -> i32;
extern fn host_thread(n: i32) -> i32;
extern fn host_err() -> bool;

extern fn on_item(n: i32, name: str) -> i32 {
    return (len(name) as i32) + n;
}

extern fn check_item(n: i32) -> result[i32, str] {
    if n == 0 { return err("zero"); }
    if n < 0 { panic("negative"); }
    return ok((100 / (n as int)) as i32);
}

// slang calls it as any function
println(on_item(1, "abc"));
println(host_run(4));
println(host_thread(4));
println(host_err());
