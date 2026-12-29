// to_str of an integer at every length, both signs and the ends of each
// width. The checks go through to_int and len, not through a printed
// integer, which has a path of its own.
let bad = 0;
let p = 1;
let digits = 1;
while digits <= 19 {
    let lo = to_str(p);
    if len(lo) != digits || (to_int(lo) ?? -1) != p { bad = bad + 1; }
    let neg = to_str(0 - p);
    if neg != "-" + lo { bad = bad + 1; }
    if p > 1 {
        let nines = to_str(p - 1);
        if len(nines) != digits - 1 || (to_int(nines) ?? -1) != p - 1 { bad = bad + 1; }
    }
    if digits < 19 { p = p * 10; }
    digits = digits + 1;
}
println("bad " + to_str(bad));
println(to_str(0) + " " + to_str(-0) + " " + to_str(7) + " " + to_str(-7));
let top = 9223372036854775807;
println(to_str(top) + " " + to_str(0 - top - 1));
let u: u64 = 18446744073709551615;
let z: u64 = 0;
println(to_str(u) + " " + to_str(z));
println(to_str(-128 as i8) + " " + to_str(255 as u8) + " " + to_str(-32768 as i16) + " " + to_str(4294967295 as u32));
