// A temporary passed to an extern fn is released once the call returns,
// as it is for a slang function. Each used to leak; tests/leaks.sh runs
// this under --mem-verify.

link "slffi";

extern fn sl_ffi_str_len(s: str) -> i32;
extern fn sl_ffi_sum_bytes(ptr: rawptr, len: i32) -> i32;

gc struct Held { b: bytes, s: str }

fn make(i: int) -> bytes { return to_bytes("a" + to_str(i)); }
fn two() -> i32 { return 2; }
fn boom(i: int) -> i32 {
    if i >= 0 { panic("boom"); }
    return 1;
}
// the bytes are already made when the second argument panics
fn panics(i: int) -> i32 {
    return sl_ffi_sum_bytes(bytes_ptr(make(i)), boom(i));
}

let h = Held { b: b"\x01\x02", s: "abc" };
let keep = to_bytes("zz");
let strs = 0;
let sums = 0;
for i in 0..200 {
    strs += sl_ffi_str_len("a" + to_str(i));
    strs += sl_ffi_str_len(to_str(sl_ffi_str_len(to_str(i))));
    sums += sl_ffi_sum_bytes(bytes_ptr(make(i)), two());
    sums += sl_ffi_sum_bytes(bytes_ptr(b"\x01\x02"), 2);
    // not temporaries: still the program's afterwards
    strs += sl_ffi_str_len(h.s) + sl_ffi_str_len("lit");
    sums += sl_ffi_sum_bytes(bytes_ptr(h.b), 2);
    sums += sl_ffi_sum_bytes(bytes_ptr(keep), 2);
}
println(strs);
println(sums);
println(h.s + " " + to_str(keep));

let failed = 0;
for i in 0..20 {
    if let v = join_wait(spawn panics(i)) { println(v); } else { failed += 1; }
}
println(failed);
