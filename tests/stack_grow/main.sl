// Forces several real task-stack grows through generated code. A task
// starts on a 4 MB stack (SL_TASK_INITIAL_STACK_SIZE, sl_core.c); a
// million frames need well over that, so growth is certain and crosses
// more than one doubling -- a translation anchored at the stack's base
// rather than its top passes a single grow and fails on the second.
//
// The result is a nonlinear function of the callee's, so the C compiler
// cannot turn the recursion into a loop: `recurse(n - 1) + len(tag)`
// was, at -O3, and the test then grew nothing. recurse takes no
// checkpoint, so the stack grows on the guard-page fault
// (sl_stack_fault_grow, sl_pool.c), or under --asan/--race at the
// entry check. tag stays live across each call, so the relocation
// has a counted pointer on every frame to carry over.
fn recurse(n: int, tag: str) -> int {
    if n <= 0 {
        return len(tag);
    }
    let sub = recurse(n - 1, tag);
    return (sub * 31 + len(tag)) % 1000003;
}

println(recurse(1000000, "grow"));
