import "time";
import "builder";

for n in [10000, 20000, 40000, 80000] {
    let t0 = time.mono();
    let s = "";
    for i in 0..n { s = s + "x"; }
    let dt = (time.mono() - t0) as int / 1000000;
    let t1 = time.mono();
    let b = builder.new_str();
    for i in 0..n { b.write("x"); }
    let out = b.finish();
    let dt2 = (time.mono() - t1) as int / 1000;
    println(to_str(n) + " bytes: + " + to_str(dt) + " ms, builder " + to_str(dt2) + " us (" + to_str(len(s) == len(out)) + ")");
}
for round in 0..3 {
    let t2 = time.mono();
    let y = builder.new_bytes();
    for i in 0..4000000 { y.write_byte(i % 256); }
    let raw = y.finish();
    println("4M write_byte ms " + to_str((time.mono() - t2) as int / 1000000) + " len " + to_str(len(raw)));
}
