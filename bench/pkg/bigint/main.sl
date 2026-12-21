import "math/big";
import "time";
import "strings";

// 2048-bit operands: 617 decimal digits, deterministic.
fn digits(seed: int, n: int) -> str {
    let s = "1";
    let x = seed;
    let parts: [str] = [];
    for i in 0..n - 1 {
        x = (x * 1103515245 + 12345) % 2147483648;
        push(parts, to_str(x % 10));
    }
    return s + strings.join(parts, "");
}

let a = big.parse(digits(7, 616), 10) ?? big.zero();
let b = big.parse(digits(11, 616), 10) ?? big.zero();
let m = big.parse(digits(13, 616) + "1", 10) ?? big.zero();
let e = big.parse(digits(17, 308), 10) ?? big.zero();
println("bits a " + to_str(a.bit_len()) + " m " + to_str(m.bit_len()) + " e " + to_str(e.bit_len()));
for round in 0..3 {
    let n = 20000;
    let t0 = time.mono();
    let sink = 0;
    for i in 0..n { sink += a.mul(b).bit_len(); }
    let mul_ns = (time.mono() - t0) as int / n;
    let t1 = time.mono();
    let p = a.mod_pow(e, m) ?? big.zero();
    let pow_us = (time.mono() - t1) as int / 1000;
    println("mul ns " + to_str(mul_ns) + " mod_pow us " + to_str(pow_us) + " (" + to_str(sink > 0 && p.bit_len() > 0) + ")");
}
