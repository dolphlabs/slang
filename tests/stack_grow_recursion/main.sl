// Recursion grows a task's stack. With no loop between the calls there is
// no checkpoint to grow it at, so the stack grows when the task runs into
// its guard page (sl_stack_fault_grow, runtime/sl_pool.c): the stack is
// copied to a bigger mapping, the words and registers pointing into it
// are translated, and the faulting instruction runs again. These used to
// die with SIGBUS at about 10,000-30,000 frames. Covered: a spawned
// task, the main task, a frame printing (a fault inside libc), a pointer
// into the caller's frame passed down (&mut), and a channel held across
// the recursion. Under ASan and TSan the runtime's fault handler is not
// installed and functions check on entry instead (SL_STACK_ENTRY_CHECK).

struct Acc {
    total: int,
    seen: [int],
}

fn depth(n: int, acc: [int]) -> int {
    if n == 0 {
        return len(acc);
    }
    let mine: [int] = [n, n + 1];
    let r = depth(n - 1, mine);
    return r + mine[0] - mine[0];
}

fn noisy(n: int) -> int {
    if n == 0 {
        return 0;
    }
    if n % 20000 == 0 {
        println("noisy " + to_str(n));
    }
    return noisy(n - 1) + 1;
}

fn walk(n: int, acc: &mut Acc) {
    if n == 0 {
        return;
    }
    let local = Acc { total: n, seen: [n] };
    acc.total = acc.total + local.total % 3 + len(local.seen);
    walk(n - 1, acc);
}

fn walked(n: int) -> int {
    let a = Acc { total: 0, seen: [] };
    walk(n, &mut a);
    return a.total;
}

fn sum_to(n: int, ch: chan[int]) -> int {
    if n == 0 {
        chan_send(ch, 7);
        return 0;
    }
    return sum_to(n - 1, ch) + n % 10;
}

fn with_chan(n: int) -> int {
    let ch: chan[int] = make_chan(1);
    let s = sum_to(n, ch);
    if let v = chan_recv(ch) {
        return s + v;
    }
    return -1;
}

fn show(label: str, h: join[int]) {
    if let v = join_wait(h) {
        println(label + " " + to_str(v));
    } else {
        println(label + " failed");
    }
}

show("spawned", spawn depth(100000, []));
show("noisy", spawn noisy(100000));
show("walked", spawn walked(100000));
show("chan", spawn with_chan(100000));
println("main " + to_str(depth(100000, [])));
