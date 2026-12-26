// Written by 'slangc bind ./odd.h'. Edit it freely: 'include' has every
// build check it against the header. A function that waits (for a
// disk, a lock, a network) should be a 'blocking extern fn'.
include "./odd.h";

pub let ODD_READ = 1;
pub let ODD_WRITE = 2;
pub let ODD_BOTH = 3;
pub let ODD_LIMIT = 16;
pub let ODD_MASK = 255;
pub let ODD_NEG = -3;
pub let ODD_NAME = "odd";
pub let ODD_RATIO = 1.5;
pub let ODD_CHAR = 97;

pub extern struct odd_node {
    next: ptr[odd_node],
    in_: i64 `c:"in"`,
    tag: [u8; 8],
    u: [u64; 2],
    mode: u32,
}
pub extern struct Odd `c:"struct odd"` {
    a: i16,
    b: u8,
}
pub extern struct odd_inner `c:"struct odd_inner"` {
    a: i32,
    in_: [u32; 1] `c:"in"`,
    one: Odd,
    many: [Odd; 2],
}

pub extern fn odd(o: ptr[Odd]) -> i32;
pub extern fn odd_open(path: str, mode: u32, err_: ptr[rawptr]) -> rawptr;
pub extern fn odd_error(db: rawptr) -> opt[str];
pub extern fn odd_copy(s: str) -> rawptr;
pub extern fn odd_sort(items: ptr[i32], n: int, fn_: extern fn(rawptr, rawptr, int) -> i32) -> int;
pub extern fn odd_len(node: ptr[odd_node], bits: rawptr, p: rawptr, buf: rawptr);
pub extern fn odd_make(type: i32, a1: u8) -> Odd;
// not here: odd_pack, since 'struct odd_packed': its fields are packed or aligned in a way of their own
pub extern fn odd_flag(f: f32, a1: float, big: u64, l: i64, s: int) -> bool;
// not here: odd_log, since it takes '...'; call it from a C file: link "./shim.c"
// not here: odd_long, since slang has no type for 'long double'
// not here: println, since slang has a function or word of that name; call it from a C file: link "./shim.c"
// not here: odd_each, since a callback takes '...'
pub extern fn odd_hex(md: rawptr, t: i8, words: ptr[u32]);
pub extern fn odd_sum(in_: odd_inner) -> i32;
