// A switch over every variant of an enum, all of whose arms leave, never
// completes. C cannot see that, so a function ending in one drew a
// -Wreturn-type warning (this suite fails on any compiler output).
enum Color { Red, Green, Blue }

enum Shape {
    Dot,
    Circle(int),
    Tag(str),
}

fn name(c: Color) -> str {
    switch c {
        case Color.Red { return "red"; }
        case Color.Green, Color.Blue { return "cool"; }
    }
}

fn label(s: Shape) -> str {
    switch s {
        case Shape.Dot { return "dot"; }
        case Shape.Circle(r) { return "circle " + to_str(r); }
        case Shape.Tag(t) { return t + "!"; }
    }
}

fn mk(i: int) -> Shape {
    if i == 0 { return Shape.Dot; }
    if i == 1 { return Shape.Circle(7); }
    return Shape.Tag("t" + to_str(i));
}

// the switch owns its scrutinee, and one switch ends another's arm
fn nested(i: int, c: Color) -> str {
    switch mk(i) {
        case Shape.Dot {
            switch c {
                case Color.Red { return "dot red"; }
                case Color.Green { return "dot green"; }
                case Color.Blue { return "dot blue"; }
            }
        }
        case Shape.Circle(r) { if r > 5 { return "big"; } else { return "small"; } }
        case Shape.Tag(t) { return t; }
    }
}

// a guard's else may end in one as well
fn pick(o: opt[str], c: Color) -> str {
    guard let v = o else {
        switch c {
            case Color.Red { return "no red"; }
            case Color.Green { return "no green"; }
            case Color.Blue { return "no blue"; }
        }
    }
    return v;
}

// a break inside a loop is the loop's
fn count(c: Color) -> int {
    switch c {
        case Color.Red {
            let n = 0;
            while true { n += 1; if n == 3 { break; } }
            return n;
        }
        case Color.Green { return 1; }
        case Color.Blue { return 2; }
    }
}

// this one does complete, by its break
fn some_break(c: Color, stop: bool) -> int {
    switch c {
        case Color.Red { if stop { break; } return 1; }
        case Color.Green { return 2; }
        case Color.Blue { return 3; }
    }
    return 9;
}

println(name(Color.Red) + " " + name(Color.Blue));
for i in 0..3 { println(label(mk(i)) + ", " + nested(i, Color.Green)); }
println(pick(some("v"), Color.Red) + ", " + pick(none, Color.Blue));
println(count(Color.Red) + count(Color.Blue));
println(some_break(Color.Red, true) + some_break(Color.Red, false));
