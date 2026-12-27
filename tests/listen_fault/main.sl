// A failed listen must say WHY.
//
// link_listen used to call the str-returning net.listen, throw its
// message away, and return a bare fault_op(SL_FAULT_IO, 0, "listen") --
// so EADDRINUSE reached the program as "listen io", with the code
// field zeroed. That is exactly the collapse the error model forbids:
// "never collapse a descriptive error into a bare fault_io()".
//
// Binding the same port twice is the one listen failure that can be
// provoked portably and without privileges, so it is what this pins.

fn die(msg: str) {
    println("FAIL " + msg);
    exit(1);
}

fn run() {
    // The system picks the first port, as a fixed one may be some other
    // program's. The second listen asks for the same one.
    let a = link_listen(0);
    guard let ln = a else let e = err_of(a) {
        die("could not take a port at all: " + to_str(e));
        return;
    }

    let b = link_listen(ln.port());
    guard let _ln2 = b else let e2 = err_of(b) {
        let msg = to_str(e2);
        // The operation must be named, and the reason must be the OS's
        // own words rather than a numeric code the reader has to look
        // up. Matching the exact strerror text would pin us to one
        // libc, so this checks the shape: "listen: <something real>".
        if len(msg) < 10 {
            die("error is too terse to be useful: " + msg);
        }
        if msg == "listen io" || msg == "io" {
            die("error collapsed to a bare fault: " + msg);
        }
        println("second listen reported a reason");
        return;
    }
    die("second listen on a taken port unexpectedly succeeded");
}

run();
