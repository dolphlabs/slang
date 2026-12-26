// a slang fn parks its task when it waits; only C can hold a worker
blocking fn f() -> int { return 1; }
println(f());
