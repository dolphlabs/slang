// one C function has one entry, so its declarations must agree on NULL
import "other";
extern fn sl_ffi_maybe_str(yes: i32) -> str;
println(sl_ffi_maybe_str(1));
println(other.maybe(0) ?? "missing");
