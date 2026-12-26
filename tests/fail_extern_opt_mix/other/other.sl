extern fn sl_ffi_maybe_str(yes: i32) -> opt[str];
pub fn maybe(yes: i32) -> opt[str] { return sl_ffi_maybe_str(yes); }
