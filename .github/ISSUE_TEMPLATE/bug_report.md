---
name: Bug report
about: The compiler, runtime or a standard package does something wrong
title: ""
labels: bug
---

<!-- Security problem? Do not file it here: see SECURITY.md. -->

**What happened, and what you expected**

**The smallest program that shows it**

```slang

```

**Environment**

- `slangc --version`:
- OS and architecture:
- C compiler (`cc --version`):

**If it is a crash, a wrong result that changes between runs, or a hang**

What do AddressSanitizer and the allocation checker say?

```sh
./slangc --asan your_program.sl --run
./slangc --mem-verify your_program.sl --run
```

And with one worker (`SLANG_WORKERS=1`)?
