// A second library in the same process, with a runtime of its own.
fn twice(n: int) -> int { return n * 2; }
extern fn other_twice(n: int) -> int { return twice(n); }
