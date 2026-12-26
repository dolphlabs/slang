// NULL from an extern fn declared `-> str` is a panic that says the fix,
// and ends only the task that made the call.

link "slffi";

extern fn sl_ffi_maybe_str(yes: i32) -> str;

fn read(yes: i32) -> str { return sl_ffi_maybe_str(yes); }

println(join_wait(spawn read(1)) ?? "failed");
let r = join_wait(spawn read(0));
if let s = r {
    println("got " + s);
} else |e| {
    println(e);
}
println("still running");
