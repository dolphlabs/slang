extern fn sl_ffi_slow_len(s: str, ms: i32) -> i32;
pub fn slow_len(s: str) -> i32 { return sl_ffi_slow_len(s, 0); }
