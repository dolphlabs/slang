// Two functions that would get the same C symbol are refused by name, not
// left to fail as a duplicate definition in the generated C.
import "a";
import "a_b";
println(a.b_c() + a_b.c());
