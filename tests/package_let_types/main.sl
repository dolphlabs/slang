// A package-level `let` has the type written on it. The type used to be
// ignored: `pub let PORT: i32 = 8080;` was an int, so passing it to a
// function that takes an i32 did not compile.

import "limits";

fn port(p: i32) -> i32 { return p; }
fn mask(m: u8) -> u8 { return m; }
fn rate(r: float) -> float { return r / 4.0; }
fn half(h: f32) -> f32 { return h; }
fn wide(n: int) -> int { return n; }

println(port(limits.PORT));
println(mask(limits.MASK));
println(limits.LOW);
println(rate(limits.RATE));
println(limits.RATE / 4);
println(half(limits.HALF));
println(limits.NAME + " " + to_str(len(limits.RAW)));
println(limits.ON);
// past the largest int, a literal is a u64 whether or not it says so
println(limits.SEED);
println(limits.BIG);
println(limits.PLAIN);
// a smaller int still widens to an int by itself
println(wide(limits.PORT));
println(limits.times_hidden(4));
println(limits.over(5.0));
