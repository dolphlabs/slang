// C passes a char *, not a slang str.
extern fn cb_names(f: extern fn(rawptr, str), ctx: rawptr);
fn on(ctx: rawptr, s: str) { println(s); }
cb_names(on, nullptr);
