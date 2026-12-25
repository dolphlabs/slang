// The arm ends in a return, but the break before it ends the switch, so
// this else falls through. It was accepted, and `v` was read unset.
fn pick(o: opt[str], k: int, stop: bool) -> str {
    guard let v = o else {
        switch k {
            case 1 { if stop { break; } return "one"; }
            default { return "other"; }
        }
    }
    return v;
}

println(pick(none, 1, true));
