import "math/vec";
import "time";

fn dot_loop(a: [float], b: [float]) -> float {
    let s = 0.0;
    for i in 0..len(a) { s += a[i] * b[i]; }
    return s;
}

let n = 1536;
let a: [float] = [];
let b: [float] = [];
for i in 0..n { push(a, (i % 97) as float / 97.0); push(b, (i % 89) as float / 89.0); }
let fa = vec.to_f32(a);
let fb = vec.to_f32(b);
let iters = 200000;
for round in 0..3 {
    let sink = 0.0;
    let t0 = time.mono();
    for i in 0..iters { sink += vec.dot(fa, fb); }
    let t_f32 = (time.mono() - t0) as int / iters;
    let t1 = time.mono();
    for i in 0..iters { sink += vec.dot(a, b); }
    let t_f64 = (time.mono() - t1) as int / iters;
    let t2 = time.mono();
    for i in 0..iters / 10 { sink += dot_loop(a, b); }
    let t_loop = (time.mono() - t2) as int / (iters / 10);
    println("ns f32 " + to_str(t_f32) + " float " + to_str(t_f64) + " loop " + to_str(t_loop) + " (" + to_str(sink > 0.0) + ")");
}
