extern fn half(n: int) -> result[int, int] { if n % 2 == 1 { return err(n); } return ok(n / 2); }
println(half(4) ?? 0);
