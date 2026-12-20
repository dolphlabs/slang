/* Tier 11, first slice: growable-stack tasks on a hand-rolled
 * context switch. main() and every spawned pthread now run their own
 * body on a task-owned buffer (sl_task_stack_init below) instead of
 * directly on the OS-provided thread stack, and sl_rt_safepoint_enter
 * (runtime_core.c) grows that buffer on demand -- still exactly one
 * task per OS thread, created and torn down with the thread itself;
 * no scheduler, no second task, no parking. Full design writeup and
 * the standalone spike that validated this mechanism (context switch
 * + grow-and-relocate, both single- and multi-threaded, plus a
 * negative control) live in the Tier 11 plan; see todo.md's Tier 11
 * entry for the pointer once that's written up there.
 *
 * The x86_64 path was validated directly (150+ spike runs, ASan-
 * free-poisoning UAF check, a negative control proving the frame-
 * pointer-chain fix is load-bearing). The arm64 path was written
 * from the AAPCS64 spec and cross-assembly/disassembly-verified
 * (encoding matches this design exactly) but has NOT run on real
 * arm64 hardware -- flagged here, not silently assumed correct.
 * Unlike x86_64 System V (no callee-saved XMM registers at all,
 * which is why the x86_64 switch below touches no FP/SSE state),
 * AAPCS64 requires d8-d15 preserved across a call, so the arm64
 * switch saves/restores them -- a real ABI divergence, not an
 * oversight to bring in line with the x86_64 file.
 *
 * Darwin (Mach-O) mangles C-linkage symbols with a leading
 * underscore; Linux (ELF) does not -- the asm below emits the
 * matching symbol name for whichever this build targets, so the
 * plain `sl_ctx_switch`/`sl_ctx_trampoline` C declarations below
 * resolve correctly either way. */

#if defined(__x86_64__)
#if defined(__APPLE__)
__asm__(
".text\n"
".globl _sl_ctx_switch\n"
".p2align 4\n"
"_sl_ctx_switch:\n"
"    push %rbp\n"
"    push %rbx\n"
"    push %r12\n"
"    push %r13\n"
"    push %r14\n"
"    push %r15\n"
"    mov  %rsp, (%rdi)\n"
"    mov  %rsi, %rsp\n"
"    pop  %r15\n"
"    pop  %r14\n"
"    pop  %r13\n"
"    pop  %r12\n"
"    pop  %rbx\n"
"    pop  %rbp\n"
"    ret\n"
".globl _sl_ctx_trampoline\n"
".p2align 4\n"
"_sl_ctx_trampoline:\n"
"    call _sl_preempt_release_initial_disable\n"
"    mov  %r12, %rdi\n"
"    call *%r13\n"
"    ud2\n"
);
/* Tier 11 eighth slice: the async-preemption trampoline -- transplanted
 * from the validated standalone spike (see the Tier 11 plan's own
 * 'Spike findings' section) essentially unchanged. PC lands at
 * sl_preempt_trampoline_entry immediately after a real, prompt
 * sigreturn from sl_preempt_handler (runtime_pool.c) -- %rsp is
 * exactly where the interrupted code left it (call it R0), only %rip
 * was rewritten. See the plan's own derivation for the full byte-by-
 * byte layout reasoning; summary: lea (never sub/add, to stay flag-
 * safe until pushfq/popfq bracket the real save/restore), 128-byte red
 * zone skip + 8-byte resume-target slot + 8-byte disable-depth-pointer
 * slot reserved first, then RFLAGS + 15 GPRs + XMM0-15, then the two
 * C helper calls, then the mirror-image restore ending in a jmp
 * through a memory operand (never a register) computed relative to
 * the already-restored %rsp -- the second review's own confirmed-sound
 * finding: no GPR is ever clobbered to hold the jump target. That slot
 * is at -136, OUTSIDE the red zone, for the final instruction: any
 * signal frame built on this stack there overwrites it (Darwin writes
 * &uc->uc_mcontext exactly there). Sound only because SIGUSR1 runs
 * SA_ONSTACK on a per-thread alternate stack; see
 * sl_rt_install_altstack (sl_pool.c).
 *
 * The three C calls run on a 16-byte-aligned %rsp, as System V requires
 * at every call. The save block is 784 bytes, a multiple of 16, so
 * without the `and` the calls inherit the interrupted %rsp's alignment,
 * and an interrupt lands anywhere -- including between a `call` and its
 * callee's first push -- leaving %rsp 8 off about half the time. The
 * unaligned %rsp is kept in %rbx, which every callee preserves (and
 * sl_ctx_switch saves across the park inside sl_preempt_yield); its own
 * value is already in the save block, and the block's two slots are
 * addressed through it. `and` writes the flags, which pushfq has
 * already saved. The alignment costs at most 8 more bytes of the
 * task's stack, well inside SL_TASK_GUARD_MARGIN. */
__asm__(
".text\n"
".globl _sl_preempt_trampoline_entry\n"
".p2align 4\n"
"_sl_preempt_trampoline_entry:\n"
"    lea  -144(%rsp), %rsp\n"
"    pushfq\n"
"    push %rax\n"
"    push %rbx\n"
"    push %rcx\n"
"    push %rdx\n"
"    push %rsi\n"
"    push %rdi\n"
"    push %rbp\n"
"    push %r8\n"
"    push %r9\n"
"    push %r10\n"
"    push %r11\n"
"    push %r12\n"
"    push %r13\n"
"    push %r14\n"
"    push %r15\n"
"    lea  -512(%rsp), %rsp\n"
"    cmpb $0, _sl_cpu_avx_ok(%rip)\n"
"    je   LSSE_SAVE\n"
"    vmovdqu %ymm0, 0(%rsp)\n"
"    vmovdqu %ymm1, 32(%rsp)\n"
"    vmovdqu %ymm2, 64(%rsp)\n"
"    vmovdqu %ymm3, 96(%rsp)\n"
"    vmovdqu %ymm4, 128(%rsp)\n"
"    vmovdqu %ymm5, 160(%rsp)\n"
"    vmovdqu %ymm6, 192(%rsp)\n"
"    vmovdqu %ymm7, 224(%rsp)\n"
"    vmovdqu %ymm8, 256(%rsp)\n"
"    vmovdqu %ymm9, 288(%rsp)\n"
"    vmovdqu %ymm10, 320(%rsp)\n"
"    vmovdqu %ymm11, 352(%rsp)\n"
"    vmovdqu %ymm12, 384(%rsp)\n"
"    vmovdqu %ymm13, 416(%rsp)\n"
"    vmovdqu %ymm14, 448(%rsp)\n"
"    vmovdqu %ymm15, 480(%rsp)\n"
"    jmp  LVEC_SAVED\n"
"LSSE_SAVE:\n"
"    movdqu %xmm0, 0(%rsp)\n"
"    movdqu %xmm1, 32(%rsp)\n"
"    movdqu %xmm2, 64(%rsp)\n"
"    movdqu %xmm3, 96(%rsp)\n"
"    movdqu %xmm4, 128(%rsp)\n"
"    movdqu %xmm5, 160(%rsp)\n"
"    movdqu %xmm6, 192(%rsp)\n"
"    movdqu %xmm7, 224(%rsp)\n"
"    movdqu %xmm8, 256(%rsp)\n"
"    movdqu %xmm9, 288(%rsp)\n"
"    movdqu %xmm10, 320(%rsp)\n"
"    movdqu %xmm11, 352(%rsp)\n"
"    movdqu %xmm12, 384(%rsp)\n"
"    movdqu %xmm13, 416(%rsp)\n"
"    movdqu %xmm14, 448(%rsp)\n"
"    movdqu %xmm15, 480(%rsp)\n"
"LVEC_SAVED:\n"
"    mov  %rsp, %rbx\n"
"    and  $-16, %rsp\n"
"    call _sl_preempt_yield\n"
"    call _sl_preempt_get_orig_pc\n"
"    movq %rax, 648(%rbx)\n"
"    call _sl_preempt_get_disable_depth_ptr\n"
"    movq %rax, 640(%rbx)\n"
"    mov  %rbx, %rsp\n"
"    cmpb $0, _sl_cpu_avx_ok(%rip)\n"
"    je   LSSE_REST\n"
"    vmovdqu 0(%rsp), %ymm0\n"
"    vmovdqu 32(%rsp), %ymm1\n"
"    vmovdqu 64(%rsp), %ymm2\n"
"    vmovdqu 96(%rsp), %ymm3\n"
"    vmovdqu 128(%rsp), %ymm4\n"
"    vmovdqu 160(%rsp), %ymm5\n"
"    vmovdqu 192(%rsp), %ymm6\n"
"    vmovdqu 224(%rsp), %ymm7\n"
"    vmovdqu 256(%rsp), %ymm8\n"
"    vmovdqu 288(%rsp), %ymm9\n"
"    vmovdqu 320(%rsp), %ymm10\n"
"    vmovdqu 352(%rsp), %ymm11\n"
"    vmovdqu 384(%rsp), %ymm12\n"
"    vmovdqu 416(%rsp), %ymm13\n"
"    vmovdqu 448(%rsp), %ymm14\n"
"    vmovdqu 480(%rsp), %ymm15\n"
"    jmp  LVEC_REST\n"
"LSSE_REST:\n"
"    movdqu 0(%rsp), %xmm0\n"
"    movdqu 32(%rsp), %xmm1\n"
"    movdqu 64(%rsp), %xmm2\n"
"    movdqu 96(%rsp), %xmm3\n"
"    movdqu 128(%rsp), %xmm4\n"
"    movdqu 160(%rsp), %xmm5\n"
"    movdqu 192(%rsp), %xmm6\n"
"    movdqu 224(%rsp), %xmm7\n"
"    movdqu 256(%rsp), %xmm8\n"
"    movdqu 288(%rsp), %xmm9\n"
"    movdqu 320(%rsp), %xmm10\n"
"    movdqu 352(%rsp), %xmm11\n"
"    movdqu 384(%rsp), %xmm12\n"
"    movdqu 416(%rsp), %xmm13\n"
"    movdqu 448(%rsp), %xmm14\n"
"    movdqu 480(%rsp), %xmm15\n"
"LVEC_REST:\n"
"    lea  512(%rsp), %rsp\n"
"    pop  %r15\n"
"    pop  %r14\n"
"    pop  %r13\n"
"    pop  %r12\n"
"    pop  %r11\n"
"    pop  %r10\n"
"    pop  %r9\n"
"    pop  %r8\n"
"    pop  %rbp\n"
"    pop  %rdi\n"
"    pop  %rsi\n"
"    pop  %rdx\n"
"    pop  %rcx\n"
"    pop  %rbx\n"
"    movq 16(%rsp), %rax\n"
"    lock decl (%rax)\n"
"    pop  %rax\n"
"    popfq\n"
"    lea  144(%rsp), %rsp\n"
"    jmp  *-136(%rsp)\n"
".globl _sl_preempt_trampoline_end\n"
"_sl_preempt_trampoline_end:\n"
);
/* Tier 11 eighth slice: sl_grower_trampoline -- identical shape to
 * sl_ctx_trampoline above MINUS the sl_preempt_release_initial_disable
 * call. The grower context (sl_task_stack_grow) reuses the same
 * argument-smuggling trick sl_ctx_trampoline provides (arg in the
 * right register for the callee), but for a fundamentally different
 * purpose than a fresh task start -- sl_ctx_trampoline's own release
 * call assumes sl_task_stack_init primed preempt_disable_depth to 1,
 * which is simply not true for a grower-context entry, and reusing
 * it here was a real, found-under-load bug: it silently decremented
 * a task's preempt_disable_depth by one on every single stack grow,
 * with nothing to balance it, corrupting the counter's own invariant
 * over repeated grows. sl_task_grower_entry (runtime_sched.c) brackets
 * its own malloc call directly with an ordinary, self-contained
 * sl_rt_preempt_disable/enable pair -- no special-casing needed once
 * this stub stops calling the fresh-task-only release for it. */
__asm__(
".text\n"
".globl _sl_grower_trampoline\n"
".p2align 4\n"
"_sl_grower_trampoline:\n"
"    mov  %r12, %rdi\n"
"    call *%r13\n"
"    ud2\n"
);
#else
__asm__(
".text\n"
".globl sl_ctx_switch\n"
".p2align 4\n"
"sl_ctx_switch:\n"
"    push %rbp\n"
"    push %rbx\n"
"    push %r12\n"
"    push %r13\n"
"    push %r14\n"
"    push %r15\n"
"    mov  %rsp, (%rdi)\n"
"    mov  %rsi, %rsp\n"
"    pop  %r15\n"
"    pop  %r14\n"
"    pop  %r13\n"
"    pop  %r12\n"
"    pop  %rbx\n"
"    pop  %rbp\n"
"    ret\n"
".globl sl_ctx_trampoline\n"
".p2align 4\n"
"sl_ctx_trampoline:\n"
"    call sl_preempt_release_initial_disable\n"
"    mov  %r12, %rdi\n"
"    call *%r13\n"
"    ud2\n"
);
/* Tier 11 eighth slice: the async-preemption trampoline -- transplanted
 * from the validated standalone spike (see the Tier 11 plan's own
 * 'Spike findings' section) essentially unchanged. PC lands at
 * sl_preempt_trampoline_entry immediately after a real, prompt
 * sigreturn from sl_preempt_handler (runtime_pool.c) -- %rsp is
 * exactly where the interrupted code left it (call it R0), only %rip
 * was rewritten. See the plan's own derivation for the full byte-by-
 * byte layout reasoning; summary: lea (never sub/add, to stay flag-
 * safe until pushfq/popfq bracket the real save/restore), 128-byte red
 * zone skip + 8-byte resume-target slot + 8-byte disable-depth-pointer
 * slot reserved first, then RFLAGS + 15 GPRs + XMM0-15, then the two
 * C helper calls, then the mirror-image restore ending in a jmp
 * through a memory operand (never a register) computed relative to
 * the already-restored %rsp -- the second review's own confirmed-sound
 * finding: no GPR is ever clobbered to hold the jump target. That slot
 * is at -136, OUTSIDE the red zone, for the final instruction: any
 * signal frame built on this stack there overwrites it (Darwin writes
 * &uc->uc_mcontext exactly there). Sound only because SIGUSR1 runs
 * SA_ONSTACK on a per-thread alternate stack; see
 * sl_rt_install_altstack (sl_pool.c).
 *
 * The three C calls run on a 16-byte-aligned %rsp, as System V requires
 * at every call. The save block is 784 bytes, a multiple of 16, so
 * without the `and` the calls inherit the interrupted %rsp's alignment,
 * and an interrupt lands anywhere -- including between a `call` and its
 * callee's first push -- leaving %rsp 8 off about half the time. The
 * unaligned %rsp is kept in %rbx, which every callee preserves (and
 * sl_ctx_switch saves across the park inside sl_preempt_yield); its own
 * value is already in the save block, and the block's two slots are
 * addressed through it. `and` writes the flags, which pushfq has
 * already saved. The alignment costs at most 8 more bytes of the
 * task's stack, well inside SL_TASK_GUARD_MARGIN. */
__asm__(
".text\n"
".globl sl_preempt_trampoline_entry\n"
".p2align 4\n"
"sl_preempt_trampoline_entry:\n"
"    lea  -144(%rsp), %rsp\n"
"    pushfq\n"
"    push %rax\n"
"    push %rbx\n"
"    push %rcx\n"
"    push %rdx\n"
"    push %rsi\n"
"    push %rdi\n"
"    push %rbp\n"
"    push %r8\n"
"    push %r9\n"
"    push %r10\n"
"    push %r11\n"
"    push %r12\n"
"    push %r13\n"
"    push %r14\n"
"    push %r15\n"
"    lea  -512(%rsp), %rsp\n"
"    cmpb $0, sl_cpu_avx_ok(%rip)\n"
"    je   .LSSE_SAVE\n"
"    vmovdqu %ymm0, 0(%rsp)\n"
"    vmovdqu %ymm1, 32(%rsp)\n"
"    vmovdqu %ymm2, 64(%rsp)\n"
"    vmovdqu %ymm3, 96(%rsp)\n"
"    vmovdqu %ymm4, 128(%rsp)\n"
"    vmovdqu %ymm5, 160(%rsp)\n"
"    vmovdqu %ymm6, 192(%rsp)\n"
"    vmovdqu %ymm7, 224(%rsp)\n"
"    vmovdqu %ymm8, 256(%rsp)\n"
"    vmovdqu %ymm9, 288(%rsp)\n"
"    vmovdqu %ymm10, 320(%rsp)\n"
"    vmovdqu %ymm11, 352(%rsp)\n"
"    vmovdqu %ymm12, 384(%rsp)\n"
"    vmovdqu %ymm13, 416(%rsp)\n"
"    vmovdqu %ymm14, 448(%rsp)\n"
"    vmovdqu %ymm15, 480(%rsp)\n"
"    jmp  .LVEC_SAVED\n"
".LSSE_SAVE:\n"
"    movdqu %xmm0, 0(%rsp)\n"
"    movdqu %xmm1, 32(%rsp)\n"
"    movdqu %xmm2, 64(%rsp)\n"
"    movdqu %xmm3, 96(%rsp)\n"
"    movdqu %xmm4, 128(%rsp)\n"
"    movdqu %xmm5, 160(%rsp)\n"
"    movdqu %xmm6, 192(%rsp)\n"
"    movdqu %xmm7, 224(%rsp)\n"
"    movdqu %xmm8, 256(%rsp)\n"
"    movdqu %xmm9, 288(%rsp)\n"
"    movdqu %xmm10, 320(%rsp)\n"
"    movdqu %xmm11, 352(%rsp)\n"
"    movdqu %xmm12, 384(%rsp)\n"
"    movdqu %xmm13, 416(%rsp)\n"
"    movdqu %xmm14, 448(%rsp)\n"
"    movdqu %xmm15, 480(%rsp)\n"
".LVEC_SAVED:\n"
"    mov  %rsp, %rbx\n"
"    and  $-16, %rsp\n"
"    call sl_preempt_yield\n"
"    call sl_preempt_get_orig_pc\n"
"    movq %rax, 648(%rbx)\n"
"    call sl_preempt_get_disable_depth_ptr\n"
"    movq %rax, 640(%rbx)\n"
"    mov  %rbx, %rsp\n"
"    cmpb $0, sl_cpu_avx_ok(%rip)\n"
"    je   .LSSE_REST\n"
"    vmovdqu 0(%rsp), %ymm0\n"
"    vmovdqu 32(%rsp), %ymm1\n"
"    vmovdqu 64(%rsp), %ymm2\n"
"    vmovdqu 96(%rsp), %ymm3\n"
"    vmovdqu 128(%rsp), %ymm4\n"
"    vmovdqu 160(%rsp), %ymm5\n"
"    vmovdqu 192(%rsp), %ymm6\n"
"    vmovdqu 224(%rsp), %ymm7\n"
"    vmovdqu 256(%rsp), %ymm8\n"
"    vmovdqu 288(%rsp), %ymm9\n"
"    vmovdqu 320(%rsp), %ymm10\n"
"    vmovdqu 352(%rsp), %ymm11\n"
"    vmovdqu 384(%rsp), %ymm12\n"
"    vmovdqu 416(%rsp), %ymm13\n"
"    vmovdqu 448(%rsp), %ymm14\n"
"    vmovdqu 480(%rsp), %ymm15\n"
"    jmp  .LVEC_REST\n"
".LSSE_REST:\n"
"    movdqu 0(%rsp), %xmm0\n"
"    movdqu 32(%rsp), %xmm1\n"
"    movdqu 64(%rsp), %xmm2\n"
"    movdqu 96(%rsp), %xmm3\n"
"    movdqu 128(%rsp), %xmm4\n"
"    movdqu 160(%rsp), %xmm5\n"
"    movdqu 192(%rsp), %xmm6\n"
"    movdqu 224(%rsp), %xmm7\n"
"    movdqu 256(%rsp), %xmm8\n"
"    movdqu 288(%rsp), %xmm9\n"
"    movdqu 320(%rsp), %xmm10\n"
"    movdqu 352(%rsp), %xmm11\n"
"    movdqu 384(%rsp), %xmm12\n"
"    movdqu 416(%rsp), %xmm13\n"
"    movdqu 448(%rsp), %xmm14\n"
"    movdqu 480(%rsp), %xmm15\n"
".LVEC_REST:\n"
"    lea  512(%rsp), %rsp\n"
"    pop  %r15\n"
"    pop  %r14\n"
"    pop  %r13\n"
"    pop  %r12\n"
"    pop  %r11\n"
"    pop  %r10\n"
"    pop  %r9\n"
"    pop  %r8\n"
"    pop  %rbp\n"
"    pop  %rdi\n"
"    pop  %rsi\n"
"    pop  %rdx\n"
"    pop  %rcx\n"
"    pop  %rbx\n"
"    movq 16(%rsp), %rax\n"
"    lock decl (%rax)\n"
"    pop  %rax\n"
"    popfq\n"
"    lea  144(%rsp), %rsp\n"
"    jmp  *-136(%rsp)\n"
".globl sl_preempt_trampoline_end\n"
"sl_preempt_trampoline_end:\n"
);
/* Tier 11 eighth slice: sl_grower_trampoline -- identical shape to
 * sl_ctx_trampoline above MINUS the sl_preempt_release_initial_disable
 * call. The grower context (sl_task_stack_grow) reuses the same
 * argument-smuggling trick sl_ctx_trampoline provides (arg in the
 * right register for the callee), but for a fundamentally different
 * purpose than a fresh task start -- sl_ctx_trampoline's own release
 * call assumes sl_task_stack_init primed preempt_disable_depth to 1,
 * which is simply not true for a grower-context entry, and reusing
 * it here was a real, found-under-load bug: it silently decremented
 * a task's preempt_disable_depth by one on every single stack grow,
 * with nothing to balance it, corrupting the counter's own invariant
 * over repeated grows. sl_task_grower_entry (runtime_sched.c) brackets
 * its own malloc call directly with an ordinary, self-contained
 * sl_rt_preempt_disable/enable pair -- no special-casing needed once
 * this stub stops calling the fresh-task-only release for it. */
__asm__(
".text\n"
".globl sl_grower_trampoline\n"
".p2align 4\n"
"sl_grower_trampoline:\n"
"    mov  %r12, %rdi\n"
"    call *%r13\n"
"    ud2\n"
);
#endif
#elif defined(__aarch64__)
#if defined(__APPLE__)
__asm__(
".text\n"
".globl _sl_ctx_switch\n"
".p2align 2\n"
"_sl_ctx_switch:\n"
"    stp x19, x20, [sp, #-16]!\n"
"    stp x21, x22, [sp, #-16]!\n"
"    stp x23, x24, [sp, #-16]!\n"
"    stp x25, x26, [sp, #-16]!\n"
"    stp x27, x28, [sp, #-16]!\n"
"    stp d8,  d9,  [sp, #-16]!\n"
"    stp d10, d11, [sp, #-16]!\n"
"    stp d12, d13, [sp, #-16]!\n"
"    stp d14, d15, [sp, #-16]!\n"
"    stp x29, x30, [sp, #-16]!\n"
"    mov x9, sp\n"
"    str x9, [x0]\n"
"    mov sp, x1\n"
"    ldp x29, x30, [sp], #16\n"
"    ldp d14, d15, [sp], #16\n"
"    ldp d12, d13, [sp], #16\n"
"    ldp d10, d11, [sp], #16\n"
"    ldp d8,  d9,  [sp], #16\n"
"    ldp x27, x28, [sp], #16\n"
"    ldp x25, x26, [sp], #16\n"
"    ldp x23, x24, [sp], #16\n"
"    ldp x21, x22, [sp], #16\n"
"    ldp x19, x20, [sp], #16\n"
"    ret\n"
".globl _sl_ctx_trampoline\n"
".p2align 2\n"
"_sl_ctx_trampoline:\n"
"    bl   _sl_preempt_release_initial_disable\n"
"    mov x0, x20\n"
"    blr x19\n"
"    brk #1\n"
);
/* arm64: the async-preemption trampoline and the stack-growth trampoline.
 *
 * Until these existed, arm64 did not build on ANY platform -- Linux or
 * Apple Silicon -- because both were only ever written in x86_64
 * assembly, and every program failed to link.
 *
 * WHY THIS IS NOT A TRANSLATION OF THE x86_64 VERSION
 *
 * The x86_64 trampoline restores every register and then jumps back
 * through a slot BELOW %rsp, at -136 -- just past the 128-byte red zone
 * that signal frames skip, so it is sound only because the preemption
 * handler runs on an alternate stack (sl_rt_install_altstack, sl_pool.c
 * has the SIGBUS it took to learn that). arm64 has neither a red zone nor a
 * memory-indirect branch: branching back needs a register, and at an
 * arbitrary interrupted instruction in C code any register may be live
 * (x16/x17 included, inside PLT stubs and veneers).
 *
 * So the final restore is done by the kernel. The trampoline saves every
 * register into an 816-byte block, yields, then raises SIGUSR2 on its own
 * thread. sl_preempt_resume_handler (sl_pool.c) writes the saved general
 * registers, sp, NZCV and the original pc into the signal context, and
 * sigreturn restores all of them atomically. No register is ever needed
 * as a scratch.
 *
 * Block layout (sl_arm_frame in sl_pool.c must match):
 *   0..247 x0-x30   248 sp   256 nzcv   264 fpsr   272 fpcr   288..799 q0-q31
 *
 * Vector state differs by platform, deliberately:
 *   Linux  restores q0-q31/fpsr/fpcr HERE, then raises the signal with raw
 *          syscalls (getpid, gettid, tgkill), which preserve vector
 *          registers. The kernel's signal frame therefore already holds
 *          the originals, and the handler never touches vector state.
 *          This matters on SVE hardware (GitHub's arm runners): there the
 *          kernel can restore vector state from an SVE record rather than
 *          the FPSIMD one, so writing FPSIMD from a handler would be
 *          silently ignored.
 *   Apple  has no stable syscall ABI but also no SVE, so the resume goes
 *          through pthread_kill in C and the handler restores NEON state
 *          from the block via uc_mcontext->__ns.
 *
 * Accepted limit, the same one x86_64 has with AVX-512: only the low 128
 * bits of each vector register are preserved. SVE upper bits live across
 * a preemption would be lost.
 *
 * The stack-growth trampoline is the x86_64 one's shape: sl_task_stack_grow
 * primes x19 (entry) and x20 (arg) in the context block, exactly as
 * sl_ctx_trampoline receives them. */
__asm__(
".text\n"
".globl _sl_preempt_trampoline_entry\n"
".p2align 2\n"
"_sl_preempt_trampoline_entry:\n"
"    sub  sp, sp, #816\n"
"    stp  x0, x1, [sp, #0]\n"
"    stp  x2, x3, [sp, #16]\n"
"    stp  x4, x5, [sp, #32]\n"
"    stp  x6, x7, [sp, #48]\n"
"    stp  x8, x9, [sp, #64]\n"
"    stp  x10, x11, [sp, #80]\n"
"    stp  x12, x13, [sp, #96]\n"
"    stp  x14, x15, [sp, #112]\n"
"    stp  x16, x17, [sp, #128]\n"
"    stp  x18, x19, [sp, #144]\n"
"    stp  x20, x21, [sp, #160]\n"
"    stp  x22, x23, [sp, #176]\n"
"    stp  x24, x25, [sp, #192]\n"
"    stp  x26, x27, [sp, #208]\n"
"    stp  x28, x29, [sp, #224]\n"
"    str  x30, [sp, #240]\n"
"    add  x0, sp, #816\n"
"    str  x0, [sp, #248]\n"
"    mrs  x0, nzcv\n"
"    str  x0, [sp, #256]\n"
"    mrs  x0, fpsr\n"
"    str  x0, [sp, #264]\n"
"    mrs  x0, fpcr\n"
"    str  x0, [sp, #272]\n"
"    stp  q0, q1, [sp, #288]\n"
"    stp  q2, q3, [sp, #320]\n"
"    stp  q4, q5, [sp, #352]\n"
"    stp  q6, q7, [sp, #384]\n"
"    stp  q8, q9, [sp, #416]\n"
"    stp  q10, q11, [sp, #448]\n"
"    stp  q12, q13, [sp, #480]\n"
"    stp  q14, q15, [sp, #512]\n"
"    stp  q16, q17, [sp, #544]\n"
"    stp  q18, q19, [sp, #576]\n"
"    stp  q20, q21, [sp, #608]\n"
"    stp  q22, q23, [sp, #640]\n"
"    stp  q24, q25, [sp, #672]\n"
"    stp  q26, q27, [sp, #704]\n"
"    stp  q28, q29, [sp, #736]\n"
"    stp  q30, q31, [sp, #768]\n"
"    bl   _sl_preempt_yield\n"
"    mov  x0, sp\n"
"    bl   _sl_preempt_arm_resume\n"
"    brk  #2\n"
".globl _sl_preempt_trampoline_end\n"
"_sl_preempt_trampoline_end:\n"
".globl _sl_grower_trampoline\n"
".p2align 2\n"
"_sl_grower_trampoline:\n"
"    mov  x0, x20\n"
"    blr  x19\n"
"    brk  #1\n"
);
#else
__asm__(
".text\n"
".globl sl_ctx_switch\n"
".p2align 2\n"
"sl_ctx_switch:\n"
"    stp x19, x20, [sp, #-16]!\n"
"    stp x21, x22, [sp, #-16]!\n"
"    stp x23, x24, [sp, #-16]!\n"
"    stp x25, x26, [sp, #-16]!\n"
"    stp x27, x28, [sp, #-16]!\n"
"    stp d8,  d9,  [sp, #-16]!\n"
"    stp d10, d11, [sp, #-16]!\n"
"    stp d12, d13, [sp, #-16]!\n"
"    stp d14, d15, [sp, #-16]!\n"
"    stp x29, x30, [sp, #-16]!\n"
"    mov x9, sp\n"
"    str x9, [x0]\n"
"    mov sp, x1\n"
"    ldp x29, x30, [sp], #16\n"
"    ldp d14, d15, [sp], #16\n"
"    ldp d12, d13, [sp], #16\n"
"    ldp d10, d11, [sp], #16\n"
"    ldp d8,  d9,  [sp], #16\n"
"    ldp x27, x28, [sp], #16\n"
"    ldp x25, x26, [sp], #16\n"
"    ldp x23, x24, [sp], #16\n"
"    ldp x21, x22, [sp], #16\n"
"    ldp x19, x20, [sp], #16\n"
"    ret\n"
".globl sl_ctx_trampoline\n"
".p2align 2\n"
"sl_ctx_trampoline:\n"
"    bl   sl_preempt_release_initial_disable\n"
"    mov x0, x20\n"
"    blr x19\n"
"    brk #1\n"
);
/* arm64 trampolines: see the Apple block above for the full design. */
__asm__(
".text\n"
".globl sl_preempt_trampoline_entry\n"
".p2align 2\n"
"sl_preempt_trampoline_entry:\n"
"    sub  sp, sp, #816\n"
"    stp  x0, x1, [sp, #0]\n"
"    stp  x2, x3, [sp, #16]\n"
"    stp  x4, x5, [sp, #32]\n"
"    stp  x6, x7, [sp, #48]\n"
"    stp  x8, x9, [sp, #64]\n"
"    stp  x10, x11, [sp, #80]\n"
"    stp  x12, x13, [sp, #96]\n"
"    stp  x14, x15, [sp, #112]\n"
"    stp  x16, x17, [sp, #128]\n"
"    stp  x18, x19, [sp, #144]\n"
"    stp  x20, x21, [sp, #160]\n"
"    stp  x22, x23, [sp, #176]\n"
"    stp  x24, x25, [sp, #192]\n"
"    stp  x26, x27, [sp, #208]\n"
"    stp  x28, x29, [sp, #224]\n"
"    str  x30, [sp, #240]\n"
"    add  x0, sp, #816\n"
"    str  x0, [sp, #248]\n"
"    mrs  x0, nzcv\n"
"    str  x0, [sp, #256]\n"
"    mrs  x0, fpsr\n"
"    str  x0, [sp, #264]\n"
"    mrs  x0, fpcr\n"
"    str  x0, [sp, #272]\n"
"    stp  q0, q1, [sp, #288]\n"
"    stp  q2, q3, [sp, #320]\n"
"    stp  q4, q5, [sp, #352]\n"
"    stp  q6, q7, [sp, #384]\n"
"    stp  q8, q9, [sp, #416]\n"
"    stp  q10, q11, [sp, #448]\n"
"    stp  q12, q13, [sp, #480]\n"
"    stp  q14, q15, [sp, #512]\n"
"    stp  q16, q17, [sp, #544]\n"
"    stp  q18, q19, [sp, #576]\n"
"    stp  q20, q21, [sp, #608]\n"
"    stp  q22, q23, [sp, #640]\n"
"    stp  q24, q25, [sp, #672]\n"
"    stp  q26, q27, [sp, #704]\n"
"    stp  q28, q29, [sp, #736]\n"
"    stp  q30, q31, [sp, #768]\n"
"    bl   sl_preempt_yield\n"
"    mov  x0, sp\n"
"    bl   sl_preempt_arm_resume\n"
"    ldr  x9, [sp, #264]\n"
"    msr  fpsr, x9\n"
"    ldr  x9, [sp, #272]\n"
"    msr  fpcr, x9\n"
"    ldp  q0, q1, [sp, #288]\n"
"    ldp  q2, q3, [sp, #320]\n"
"    ldp  q4, q5, [sp, #352]\n"
"    ldp  q6, q7, [sp, #384]\n"
"    ldp  q8, q9, [sp, #416]\n"
"    ldp  q10, q11, [sp, #448]\n"
"    ldp  q12, q13, [sp, #480]\n"
"    ldp  q14, q15, [sp, #512]\n"
"    ldp  q16, q17, [sp, #544]\n"
"    ldp  q18, q19, [sp, #576]\n"
"    ldp  q20, q21, [sp, #608]\n"
"    ldp  q22, q23, [sp, #640]\n"
"    ldp  q24, q25, [sp, #672]\n"
"    ldp  q26, q27, [sp, #704]\n"
"    ldp  q28, q29, [sp, #736]\n"
"    ldp  q30, q31, [sp, #768]\n"
"    mov  x8, #172\n"
"    svc  #0\n"
"    mov  x9, x0\n"
"    mov  x8, #178\n"
"    svc  #0\n"
"    mov  x1, x0\n"
"    mov  x0, x9\n"
"    mov  x2, #12\n"
"    mov  x8, #131\n"
"    svc  #0\n"
"    brk  #2\n"
".globl sl_preempt_trampoline_end\n"
"sl_preempt_trampoline_end:\n"
".globl sl_grower_trampoline\n"
".p2align 2\n"
"sl_grower_trampoline:\n"
"    mov  x0, x20\n"
"    blr  x19\n"
"    brk  #1\n"
);
#endif
#else
#error "sl_ctx_switch: unsupported architecture (only x86_64 and aarch64 have a runtime_sched.c backend)"
#endif

/* sl_recover_save / sl_recover_jump: setjmp and longjmp for protected
 * calls (sl_protect_run), written here rather than taken from libc
 * because glibc's jmp_buf mangles the stack and frame pointers. A task's
 * stack can be relocated while a protected call runs, and the relocation
 * translates every live stack word that points into the old stack --
 * which only works on pointers stored as they are.
 *
 * x86_64 (SysV and Darwin): rbx, rbp, r12-r15, the caller's rsp, the
 * return address. arm64 (AAPCS64): x19-x28, fp, lr, sp, d8-d15. */
#if defined(__APPLE__)
#define SL_RECOVER_SYM(n) "_" n
#else
#define SL_RECOVER_SYM(n) n
#endif
#if defined(__x86_64__)
__asm__(
".text\n"
".globl " SL_RECOVER_SYM("sl_recover_save") "\n"
".p2align 4\n"
SL_RECOVER_SYM("sl_recover_save") ":\n"
"    mov  %rbx, 0(%rdi)\n"
"    mov  %rbp, 8(%rdi)\n"
"    mov  %r12, 16(%rdi)\n"
"    mov  %r13, 24(%rdi)\n"
"    mov  %r14, 32(%rdi)\n"
"    mov  %r15, 40(%rdi)\n"
"    lea  8(%rsp), %rdx\n"
"    mov  %rdx, 48(%rdi)\n"
"    mov  (%rsp), %rdx\n"
"    mov  %rdx, 56(%rdi)\n"
"    xor  %eax, %eax\n"
"    ret\n"
".globl " SL_RECOVER_SYM("sl_recover_jump") "\n"
".p2align 4\n"
SL_RECOVER_SYM("sl_recover_jump") ":\n"
"    mov  0(%rdi), %rbx\n"
"    mov  8(%rdi), %rbp\n"
"    mov  16(%rdi), %r12\n"
"    mov  24(%rdi), %r13\n"
"    mov  32(%rdi), %r14\n"
"    mov  40(%rdi), %r15\n"
"    mov  48(%rdi), %rsp\n"
"    mov  $1, %eax\n"
"    jmp  *56(%rdi)\n"
);
#elif defined(__aarch64__)
__asm__(
".text\n"
".globl " SL_RECOVER_SYM("sl_recover_save") "\n"
".p2align 2\n"
SL_RECOVER_SYM("sl_recover_save") ":\n"
"    stp  x19, x20, [x0, #0]\n"
"    stp  x21, x22, [x0, #16]\n"
"    stp  x23, x24, [x0, #32]\n"
"    stp  x25, x26, [x0, #48]\n"
"    stp  x27, x28, [x0, #64]\n"
"    stp  x29, x30, [x0, #80]\n"
"    mov  x2, sp\n"
"    str  x2, [x0, #96]\n"
"    stp  d8, d9, [x0, #104]\n"
"    stp  d10, d11, [x0, #120]\n"
"    stp  d12, d13, [x0, #136]\n"
"    stp  d14, d15, [x0, #152]\n"
"    mov  w0, #0\n"
"    ret\n"
".globl " SL_RECOVER_SYM("sl_recover_jump") "\n"
".p2align 2\n"
SL_RECOVER_SYM("sl_recover_jump") ":\n"
"    ldp  x19, x20, [x0, #0]\n"
"    ldp  x21, x22, [x0, #16]\n"
"    ldp  x23, x24, [x0, #32]\n"
"    ldp  x25, x26, [x0, #48]\n"
"    ldp  x27, x28, [x0, #64]\n"
"    ldp  x29, x30, [x0, #80]\n"
"    ldr  x2, [x0, #96]\n"
"    mov  sp, x2\n"
"    ldp  d8, d9, [x0, #104]\n"
"    ldp  d10, d11, [x0, #120]\n"
"    ldp  d12, d13, [x0, #136]\n"
"    ldp  d14, d15, [x0, #152]\n"
"    mov  w0, #1\n"
"    ret\n"
);
#endif

/* How far the CALLER's stack pointer was from 16-byte alignment at its
 * `call` (x86_64) or right now (arm64, where the hardware keeps sp
 * aligned): 0 when the ABI holds. Leaf asm, so no compiler-chosen frame
 * sits between the call and the read. Only the SLANG_SCHED_STAT check in
 * sl_preempt_yield calls it: a C function entered misaligned passes the
 * same misalignment to everything it calls, so one probe from inside
 * sl_preempt_yield tells whether the async trampoline called it
 * aligned. */
__asm__(
".text\n"
#if defined(__APPLE__)
".globl _sl_rt_call_misalign\n"
".p2align 4\n"
"_sl_rt_call_misalign:\n"
#else
".globl sl_rt_call_misalign\n"
".p2align 4\n"
"sl_rt_call_misalign:\n"
#endif
#if defined(__x86_64__)
"    lea  8(%rsp), %rax\n"
"    and  $15, %eax\n"
"    ret\n"
#else
"    mov  x0, sp\n"
"    and  x0, x0, #15\n"
"    ret\n"
#endif
);

/* sl_rt_call_on_stack(fn, arg, top): call fn(arg) with the stack pointer
 * set to `top` (16-byte aligned, the high end of free memory), and come
 * back on the caller's stack. The caller's frame pointer stays the link, so a
 * backtrace from inside fn walks back onto the original stack.
 *
 * x86_64: rbp, which fn preserves, holds the caller's rsp across the
 * call. `top` aligned and one push of the return address gives fn the
 * rsp % 16 == 8 that System V requires at entry. arm64: x29 the same,
 * with sp already 16-aligned at the blr as AAPCS64 requires. */
__asm__(
".text\n"
#if defined(__APPLE__)
".globl _sl_rt_call_on_stack\n"
".p2align 4\n"
"_sl_rt_call_on_stack:\n"
#else
".globl sl_rt_call_on_stack\n"
".p2align 4\n"
"sl_rt_call_on_stack:\n"
#endif
#if defined(__x86_64__)
"    push %rbp\n"
"    mov  %rsp, %rbp\n"
"    mov  %rdx, %rsp\n"
"    mov  %rdi, %rax\n"
"    mov  %rsi, %rdi\n"
"    call *%rax\n"
"    mov  %rbp, %rsp\n"
"    pop  %rbp\n"
"    ret\n"
#else
"    stp  x29, x30, [sp, #-16]!\n"
"    mov  x29, sp\n"
"    mov  sp, x2\n"
"    mov  x16, x0\n"
"    mov  x0, x1\n"
"    blr  x16\n"
"    mov  sp, x29\n"
"    ldp  x29, x30, [sp], #16\n"
"    ret\n"
#endif
);

void sl_ctx_switch(void **old_rsp_slot, void *new_rsp);
void sl_ctx_trampoline(void);
void sl_grower_trampoline(void); /* Tier 11 eighth slice -- see its own
    comment above (right after sl_preempt_trampoline_end) */
/* Every C function called FROM the __asm__ blocks above is marked
 * __attribute__((used)). The assembly is an opaque string to the C
 * optimizer, so under -flto nothing visibly calls these, and GCC drops
 * them: on Linux every slang program -- hello included -- failed to link
 * with "undefined reference to sl_preempt_yield". clang on macOS happened
 * to keep them, which is why it went unnoticed until the first Linux
 * build. sl_cpu_avx_ok (sl_core.c) already carried the same attribute for
 * the same reason. */
void sl_preempt_arm_resume(void *frame); /* arm64 trampoline tail, sl_pool.c */
void sl_preempt_release_initial_disable(void); /* Tier 11 eighth slice
    -- called from sl_ctx_trampoline above, defined further down in
    this file, near sl_task_stack_init. Deliberately NOT static, same
    reasoning as sl_ctx_switch/sl_ctx_trampoline just above: it's
    called exclusively from raw asm, invisible to the C compiler's own
    call-graph analysis -- a static definition looked, to the
    optimizer, like dead code with zero real callers and was
    eliminated at -O2, producing a real, empirically-caught link
    error ("symbol not found") the first time this was actually
    built end to end, not a hypothetical concern. */
void sl_preempt_trampoline_entry(void); /* Tier 11 eighth slice -- the
    async-preemption trampoline itself, defined in asm above. Never
    called directly from C; sl_preempt_handler (runtime_pool.c)
    rewrites an interrupted context's own PC to point here. */
void sl_preempt_trampoline_end(void); /* address-range marker only,
    never executed -- sl_preempt_handler uses
    [sl_preempt_trampoline_entry, sl_preempt_trampoline_end) as a hard,
    counter-independent veto: never re-preempt the trampoline's own
    code, no matter what preempt_disable_depth says. See the plan's
    own derivation (standalone spike, Bug 1/the release-to-jmp tail)
    for why a counter-based bracket alone provably cannot close this
    gap and a PC-range check can. */
long sl_rt_call_misalign(void);
void sl_preempt_yield(void); /* called from the trampoline asm above,
    defined below, near sl_preempt_release_initial_disable */
void *sl_preempt_get_orig_pc(void);
void *sl_preempt_get_disable_depth_ptr(void);

/* sl_task itself is defined earlier, in RUNTIME[] (runtime_core.c) --
 * sl_rt_safepoint_enter/exit need its complete type at their own
 * definition site, which is emitted well before this file. See the
 * comment there for the full reasoning; everything below just USES
 * sl_task, it doesn't redefine it. */

/* Saved-register block layout, low address (= the saved rsp) to
 * high, exactly mirroring sl_ctx_switch's own push order in
 * reverse -- see ctx_x86_64.s / ctx_arm64.s spike headers for the
 * full derivation. SAVED_FP_OFF is where a fresh (or currently
 * suspended) task's own frame-pointer register sits within this
 * block; the grow-and-relocate frame-pointer-chain walk below
 * seeds from exactly this offset. Architecture-specific, not a
 * port bug: x86_64's push-based layout puts it at +40 (6
 * registers before it); arm64's stp-pair layout puts it at +0
 * (pushed last, into the first pair popped).
 *
 * SL_CTX_BLOCK_SIZE is the total save-block size sl_ctx_make must
 * reserve when synthesizing a fresh context below. */
#if defined(__x86_64__)
#define SAVED_FP_OFF 40
#define SL_CTX_BLOCK_SIZE 56 /* 7 slots x 8 bytes */
#elif defined(__aarch64__)
#define SAVED_FP_OFF 0
#define SL_CTX_BLOCK_SIZE 160 /* 10 stp pairs x 16 bytes */
#endif

/* Prime a fresh context: t->stack_base/stack_size must already be
 * set. On first switch-in, entry(arg) starts running on this
 * task's own stack; entry must never return. */
static void sl_ctx_make(sl_task *t, void (*entry)(void *), void *arg) {
    uintptr_t top = ((uintptr_t)t->stack_base + t->stack_size) &
                    ~(uintptr_t)15;
#if defined(__x86_64__)
    /* low->high: r15, r14, r13, r12, rbx, rbp, return_address --
     * r13/r12 smuggle entry/arg through to sl_ctx_trampoline (still
     * hold their synthesized values immediately after the pop
     * sequence's implicit ret lands there). rbp=NULL terminates
     * the frame-pointer-chain walk at task entry. */
    void **sp = (void **)(top - SL_CTX_BLOCK_SIZE);
    sp[0] = NULL;              /* r15 */
    sp[1] = NULL;              /* r14 */
    sp[2] = (void *)entry;     /* r13 */
    sp[3] = arg;               /* r12 */
    sp[4] = NULL;              /* rbx */
    sp[5] = NULL;              /* rbp -- terminates fp-chain walk */
    sp[6] = (void *)sl_ctx_trampoline; /* return address */
    t->rsp = sp;
#elif defined(__aarch64__)
    /* x19/x20 smuggle entry/arg through to sl_ctx_trampoline (same
     * trick, arm64's callee-saved GPRs in place of r13/r12); x29=0
     * terminates the frame-pointer-chain walk; x30 is what sl_ctx_
     * switch's own `ret` (br x30) jumps to on first resume. */
    unsigned char *base = (unsigned char *)(top - SL_CTX_BLOCK_SIZE);
    void **slot = (void **)base;
    slot[0] = NULL;                     /* x29 (fp) */
    slot[1] = (void *)sl_ctx_trampoline; /* x30 (lr) */
    for (int i = 2; i < 18; i++) slot[i] = NULL; /* d14..x22, unused */
    slot[18] = (void *)entry; /* x19 */
    slot[19] = arg;           /* x20 */
    t->rsp = base;
#endif
}

/* ---- task stacks: mapped, with a guard page underneath ------------
 *
 * A task stack used to be a plain malloc() block. Overflowing one
 * therefore did not fault -- it silently overwrote whatever the
 * allocator had placed below, which under a task-heavy workload is
 * routinely ANOTHER TASK'S STACK, including the return address that
 * task would later jump through. The crash then surfaced minutes
 * later, in an unrelated task, as a jump to a heap address: an
 * EXC_BAD_ACCESS whose faulting address IS the program counter.
 *
 * That was not a hypothetical. A canary zone below every stack was
 * clobbered 1-3 times per run of stress_test/concurrent_compute under
 * amplified preemption, up to 2336 bytes deep -- which also explains
 * why raising SL_TASK_GUARD_MARGIN from 1024 to 2048 never helped: the
 * overflow simply reaches further than the margin does.
 *
 * A PROT_NONE page below the usable region turns that silent
 * corruption into an immediate, precise fault AT THE INSTANT OF THE
 * OVERFLOW, in the task that caused it, with the offending frame still
 * on the stack. It does not make overflow impossible; it makes it
 * report itself instead of damaging a bystander.
 *
 * Cost is address space, not resident memory: the guard page is never
 * backed, and mapped stack pages fault in only as they are touched.
 * On a 4KB-page system (x86_64, and Linux on arm64) an 8KB stack costs
 * 12KB of address space and the same 8KB resident as before. On a
 * 16KB-page system (Apple Silicon) the usable region rounds up to
 * 16KB, so a task's minimum resident stack doubles -- a real cost,
 * accepted because silent cross-task corruption is worse than a page
 * of slack.
 *
 * stack_size is kept page-rounded so the unmap length is always
 * derivable as guard + stack_size, with no extra field on sl_task. */

#ifndef MAP_ANONYMOUS
#define MAP_ANONYMOUS MAP_ANON
#endif

static size_t sl_stack_page(void) {
    static size_t pg = 0;
    if (!pg) {
        long v = sysconf(_SC_PAGESIZE);
        pg = (v > 0) ? (size_t)v : 4096;
    }
    return pg;
}

static size_t sl_stack_round(size_t want) {
    size_t pg = sl_stack_page();
    return ((want + pg - 1) / pg) * pg;
}

/* Returns the mapping base; *usable is updated to the page-rounded
   size, and the caller's stack_base is base + one guard page. */
/* ASan keeps the poison of a finished task's frame redzones in its shadow
 * after the task is gone: it is not told about green-task stack switches.
 * A recycled task stack, or a fresh mapping at the address of an unmapped
 * one, then reports the next task's first writes (sl_ctx_make's context
 * block) as a stack-buffer-underflow. Clear a stack's shadow whenever it is
 * handed to a new task. A no-op without ASan. */
#if defined(__SANITIZE_ADDRESS__)
#define SL_STACK_ASAN 1
#elif defined(__has_feature)
#if __has_feature(address_sanitizer)
#define SL_STACK_ASAN 1
#endif
#endif
#ifdef SL_STACK_ASAN
#include <sanitizer/asan_interface.h>
static void sl_stack_unpoison(void *base, size_t n) {
    __asan_unpoison_memory_region(base, n);
}
#else
static void sl_stack_unpoison(void *base, size_t n) {
    (void)base;
    (void)n;
}
#endif

static void *sl_stack_map(size_t *usable) {
    size_t pg = sl_stack_page();
    size_t sz = sl_stack_round(*usable);
    void *base = mmap(NULL, pg + sz, PROT_READ | PROT_WRITE,
                      MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (base == MAP_FAILED)
        return NULL;
    /* The lowest page is the guard. Losing this mprotect would leave a
       working stack with no protection at all, so a failure here is
       fatal rather than ignored. */
    if (mprotect(base, pg, PROT_NONE) != 0) {
        munmap(base, pg + sz);
        return NULL;
    }
    sl_stack_unpoison((char *)base + pg, sz);
    *usable = sz;
    return base;
}

static void sl_stack_unmap(void *base, size_t usable) {
    if (base)
        munmap(base, sl_stack_page() + usable);
}

static void *sl_task_translate(void *ptr, void *old_base, size_t old_size,
                              void *new_base, size_t new_size) {
    uintptr_t p = (uintptr_t)ptr;
    uintptr_t ob = (uintptr_t)old_base;
    if (!ptr || p < ob || p >= ob + old_size) return ptr;
    /* Anchor at the buffer's TOP, not its base -- the stack grows
     * downward, and the guard check (SL_TASK_GUARD_MARGIN, defined
     * with sl_task in RUNTIME[]) measures distance from the base, so
     * a base-anchored translation would leave that distance
     * unchanged, create zero headroom, and regrow infinitely on the
     * very next check. See the plan's design section for the full
     * derivation -- this was a real bug caught in review before
     * implementation, not a guess. */
    uintptr_t depth_from_old_top = (ob + old_size) - p;
    uintptr_t nb = (uintptr_t)new_base;
    return (void *)((nb + new_size) - depth_from_old_top);
}

static _Thread_local unsigned char sl_grower_stack[65536]; /* MUST stay
    _Thread_local: spawn already creates genuinely concurrent OS
    threads today, and two tasks on two different threads can grow
    at overlapping times -- a shared scratch stack would let them
    corrupt each other's in-flight relocation state. Caught in
    review before implementation, and separately reproduced as a
    reliable (30/30) crash in the spike's own negative control.
    */
static _Thread_local void *sl_grower_rsp;
/* sl_task_stack_grow runs on the task's stack and is inlined into task
   code, so it reaches both through these (SL_RT_TLS_ADDR_FN). */
SL_RT_TLS_ADDR_FN(sl_rt_tls_grower_stack, unsigned char, sl_grower_stack[0])
SL_RT_TLS_ADDR_FN(sl_rt_tls_grower_rsp, void *, sl_grower_rsp)

/* sl_rt_native_rsp is defined earlier, in RUNTIME[] (runtime_core.c) --
 * sl_rt_error needs it at its own definition site, well before this
 * file is emitted. See the comment there for the full reasoning;
 * everything below just uses it, it doesn't redefine it. */

/* The task-stack copy, and the ONLY thing here exempted from
 * AddressSanitizer -- deliberately a one-line wrapper rather than the
 * attribute on sl_task_grower_entry itself, so the safepoint-chain
 * translation below keeps full ASan coverage.
 *
 * A task stack is a malloc'd buffer that real function frames have run
 * on, so ASan has poisoned parts of it (redzones around each frame's
 * locals) as stack memory it owns. Copying the buffer wholesale is
 * exactly what this design requires -- see the red-zone comment at the
 * call site for why it must be the WHOLE buffer, not just the live
 * range -- but ASan cannot model relocating a stack, and reports the
 * copy as a stack-buffer-underflow: reproducible 6/6 at -O0 and 8/8 at
 * -O2 on tests/stack_grow before this, which made ASan unusable on any
 * program that grows a stack. Same category, and same remedy, as
 * SL_GC_NO_ASAN on the collector's conservative stack scan; it is a
 * false positive about an operation ASan has no vocabulary for, not a
 * suppression of a real finding. */
#if defined(__has_feature)
#if __has_feature(address_sanitizer)
#define SL_STACK_COPY_BY_HAND 1
#endif
#endif
#if defined(__SANITIZE_ADDRESS__)
#define SL_STACK_COPY_BY_HAND 1
#endif
#ifdef SL_STACK_COPY_BY_HAND
/* Under ASan only, copy by hand instead of calling memcpy. The
 * no_sanitize attribute alone is NOT enough here, which is worth
 * stating because it looks like it should be: the attribute suppresses
 * INSTRUMENTATION of this function's own accesses, but memcpy is also
 * INTERCEPTED by the ASan runtime, and __asan_memcpy does its own
 * shadow check no matter who called it. The first attempt at this fix
 * kept the memcpy and changed nothing -- still 6/6 at -O0 and 8/8 at
 * -O2 -- with __asan_memcpy sitting at frame #0 of the report, which
 * is what gave it away. A hand-rolled loop inside a no_sanitize
 * function calls no interceptor and is not instrumented, so it is the
 * only form that actually works. Word-at-a-time so a 16KB stack
 * relocation stays cheap; ASan builds are the only ones that pay for
 * it at all. */
SL_GC_NO_ASAN
static void sl_stack_relocate_copy(void *dst, const void *src, size_t n) {
    unsigned char *d = (unsigned char *)dst;
    const unsigned char *s = (const unsigned char *)src;
    size_t i = 0;
    if (((uintptr_t)d % sizeof(size_t)) == 0 &&
        ((uintptr_t)s % sizeof(size_t)) == 0) {
        size_t *dw = (size_t *)dst;
        const size_t *sw = (const size_t *)src;
        size_t nw = n / sizeof(size_t);
        for (size_t w = 0; w < nw; w++) dw[w] = sw[w];
        i = nw * sizeof(size_t);
    }
    for (; i < n; i++) d[i] = s[i];
}
#else
static void sl_stack_relocate_copy(void *dst, const void *src, size_t n) {
    memcpy(dst, src, n);
}
#endif

static void sl_task_grower_entry(void *arg) {
    sl_task *t = (sl_task *)arg;
#ifdef SL_ASAN
    __sanitizer_finish_switch_fiber(NULL, NULL, NULL); /* on the grower stack */
#endif
    /* Tier 11 eighth slice: bracketed entry through right before the
     * switch back (never entry-to-return -- this function's own switch
     * never returns; the grower stack is reused fresh next time). Self-
     * contained now that sl_grower_trampoline (not sl_ctx_trampoline)
     * is what reaches this function -- no fresh-task-start release to
     * account for. Covers malloc AND free below: both touch libSystem's
     * own internal zone locks, and an async preemption mid-either was
     * the concrete, empirically-reproduced bug this closes (a task
     * migrating to a different OS thread mid-malloc/free abandons that
     * thread's own os_unfair_lock hold, corrupting the allocator's
     * internal state -- observed directly as os_unfair_lock's own
     * 'recursive lock' abort on a LATER, unrelated allocation on the
     * same OS thread). */
    sl_rt_preempt_disable();
    void *old_base = t->stack_base;
    void *old_raw = t->raw_base;
    size_t old_size = t->stack_size;
    void *old_rsp = t->rsp;

    size_t new_size = old_size * 2;
    void *raw = sl_stack_map(&new_size);
    if (!raw) { sl_rt_error("out of memory growing task stack", 0, 0); }
    void *new_base = (void *)((char *)raw + sl_stack_page());

    /* Copy the ENTIRE old buffer to the END of the new one -- never
     * just the live range above rsp: this is what keeps the x86_64
     * red zone (up to 128 bytes below rsp a leaf frame may have used
     * without moving rsp) correct for free. Load-bearing, not
     * incidental. */
    sl_stack_relocate_copy((char *)new_base + (new_size - old_size),
                            old_base, old_size);

    /* translate the safepoint chain */
    for (sl_safepoint *sp = t->safepoint_top; sp; sp = sp->prev) {
        sl_safepoint *new_sp = (sl_safepoint *)sl_task_translate(
            sp, old_base, old_size, new_base, new_size);
        new_sp->prev = (sl_safepoint *)sl_task_translate(
            sp->prev, old_base, old_size, new_base, new_size);
        new_sp->roots = (void **)sl_task_translate(
            sp->roots, old_base, old_size, new_base, new_size);
    }
    t->safepoint_top = (sl_safepoint *)sl_task_translate(
        t->safepoint_top, old_base, old_size, new_base, new_size);
    /* The recover chain's links live on the stack and are translated by
       the scan of live words below; the head lives here. */
    t->recover = (sl_recover *)sl_task_translate(
        t->recover, old_base, old_size, new_base, new_size);
    /* the panic-unwind chain: links and slots on the stack are words the
       scan below translates; the head is here */
    t->uw_top = (sl_uw_frame *)sl_task_translate(
        t->uw_top, old_base, old_size, new_base, new_size);

    /* translate the frame-pointer chain -- a SECOND, independent
     * structural chain a raw memcpy alone leaves dangling: every
     * saved-fp except the outermost would otherwise still point
     * into the just-freed old buffer, corrupted lazily and
     * silently as each caller frame returns and reloads through
     * it. See SAVED_FP_OFF above for why this offset is
     * architecture-specific. */
    void *old_fp = *(void **)((char *)old_rsp + SAVED_FP_OFF);

    t->rsp = sl_task_translate(old_rsp, old_base, old_size, new_base,
                               new_size);

    /* Tier 11 eighth slice: the chain's FIRST link -- the saved-fp
     * sitting in the context block sl_ctx_switch built a few
     * instructions ago, which its mirror-image `pop %rbp` (x86_64) /
     * `ldp x29, x30` (arm64) will restore the moment we switch back
     * into t. The loop below fixes up the saved-fp INSIDE each frame it
     * walks, but it starts by READING this slot and never writes to it,
     * so this one link kept its verbatim, memcpy'd old-buffer value --
     * and it is the one link that goes straight into a register.
     * Consequence: sl_task_stack_grow's own frame resumed with %rbp
     * pointing into the buffer free()'d ten lines below, and its `leave`
     * (mov %rbp, %rsp) then moved %rsp there too, so the task carried on
     * running -- correctly, since the freed bytes are still a faithful
     * copy of themselves -- on freed memory, for the rest of its life or
     * until malloc handed that block to someone else. Everything ELSE
     * about the task said otherwise: stack_base/stack_size, the
     * translated safepoint chain, and sl_preempt_handler's own stack-
     * range veto all named the NEW buffer, so the collector scanned
     * frames nothing was executing in, and the guard-margin probe (a
     * new-buffer base minus an old-buffer address, unsigned) came out
     * astronomically large and never grew again. Found by probing the
     * resumed frame's own address against [stack_base, stack_base +
     * stack_size) right after the switch back: inside=0 on every single
     * grow, 3/3, in a deep-recursion test -- which still printed the
     * right answer, the signature of a use-after-free whose block simply
     * had not been reused yet. Ordered before the walk (and after t->rsp
     * is translated) purely so the write lands in the new buffer through
     * an already-correct pointer; the two fixups are independent. */
    *(void **)((char *)t->rsp + SAVED_FP_OFF) =
        sl_task_translate(old_fp, old_base, old_size, new_base, new_size);

    while (old_fp && (uintptr_t)old_fp >= (uintptr_t)old_base &&
          (uintptr_t)old_fp < (uintptr_t)old_base + old_size) {
        void *new_fp = sl_task_translate(old_fp, old_base, old_size,
                                         new_base, new_size);
        void *old_next_fp = *(void **)old_fp;
        void *new_next_fp = sl_task_translate(old_next_fp, old_base,
                                              old_size, new_base, new_size);
        *(void **)new_fp = new_next_fp;
        old_fp = old_next_fp;
    }

    /* Every OTHER pointer into the old stack. The two chains above are
     * the pointers this runtime created; the C compiler creates more,
     * and nothing named them. At -O2 clang hoists a loop-invariant
     * stack address -- `&local`, a roots array -- into a callee-saved
     * register BEFORE a call that grows the stack, and reuses the
     * register afterwards:
     *
     *     leaq -0x50(%rbp), %r15      ; &_sl_sp54, computed once
     *     callq sl_net_tls_recv       ; grows: stack copied, old unmapped
     *     movq %r15, %rdi             ; pre-relocation address
     *     callq sl_rt_safepoint_enter ; writes through it
     *
     * Those registers are not lost: sl_ctx_switch pushed them into the
     * context block at t->rsp, and every frame between here and the top
     * pushed its own on entry. So they are all ON the stack, just at
     * offsets nothing records -- which is why this is a scan of every
     * live word rather than a third precise walk.
     *
     * Before guard-paged stacks the old buffer was free()d, so these
     * writes landed silently in freed heap memory: corruption that
     * surfaced far away, if at all. Once it was munmap()ed they became
     * an immediate SEGV, which is how this was found -- a spawned task
     * calling a helper that did TLS I/O crashed 3/3, while the same
     * I/O inline in the task, or in an unspawned function, did not.
     *
     * Conservative, and the false-positive case is stated rather than
     * hidden: a non-pointer word that happens to equal an address inside
     * the OLD stack's mapping would be rewritten. That window is a few
     * kilobytes of a 64-bit address space chosen by mmap, so an integer
     * would have to be an address in all but name. The walks above
     * already rewrote their links to NEW addresses, which fall outside
     * the old range, so nothing here is translated twice. */
    {
        uintptr_t lo = (uintptr_t)t->rsp & ~(uintptr_t)(sizeof(void *) - 1);
        uintptr_t hi = (uintptr_t)new_base + new_size;
        uintptr_t ob = (uintptr_t)old_base;
        for (uintptr_t a = lo; a + sizeof(void *) <= hi;
             a += sizeof(void *)) {
            uintptr_t v = (uintptr_t)*(void **)a;
            if (v >= ob && v < ob + old_size)
                *(void **)a = sl_task_translate((void *)v, old_base, old_size,
                                                new_base, new_size);
        }
    }

    sl_stack_unmap(old_raw, old_size); /* NOT old_base -- see sl_task's
                       own raw_base field comment (runtime_core.c) for
                       why these differ: raw_base is the mapping,
                       stack_base is one guard page above it */
    t->stack_base = new_base;
    t->raw_base = raw;
    t->stack_size = new_size;
    t->grows_seen++;
    sl_rt_preempt_enable();

#ifdef SL_ASAN
    /* NULL: this grower context is done; the task continues on its new
       stack, whose bounds ASan must check against from here. */
    __sanitizer_start_switch_fiber(NULL, t->stack_base, t->stack_size);
#endif
    sl_ctx_switch(&sl_grower_rsp, t->rsp);
    fprintf(stderr, "slang: internal error: grower context resumed "
                    "after switching back -- unreachable\n");
    abort(); /* genuinely unreachable -- a can't-happen guard, never
                routed through sl_rt_error's panic-recovery machinery */
}

/* Growth switches to a dedicated grower context (its own small
 * scratch stack) rather than growing in place, because a running C
 * frame's own stack cannot be moved out from under itself in
 * portable C -- see the plan's design section for the full
 * reasoning. Called from sl_rt_safepoint_enter (runtime_core.c),
 * forward-declared there since this definition comes much later. */
static void sl_task_stack_grow(sl_task *t) {
    /* Tier 11 eighth slice: bracketed entry-to-return -- NOT just
     * sl_task_grower_entry's own internal bracket further down. This
     * function's job before that point -- priming sl_grower_stack/
     * sl_grower_rsp -- is a _Thread_local scratch buffer OWNED BY
     * WHICHEVER OS THREAD IS CURRENTLY RUNNING t, and the priming writes
     * plus the sl_ctx_switch call below that actually USES them are two
     * separate steps with no protection between them. An async signal
     * landing in that window (%rsp is still on t's own task stack here,
     * so neither the stack-range nor trampoline-range veto in
     * sl_preempt_handler catches it) suspends t mid-grow; if t is later
     * RESUMED ON A DIFFERENT WORKER -- routine under this scheduler,
     * any idle worker can dequeue any queued task -- execution continues
     * from async_orig_pc, still inside this function, and reads
     * sl_grower_rsp from THAT DIFFERENT THREAD'S OWN, UNRELATED
     * thread-local storage: either never-initialized garbage, or a
     * stale value left over from that thread's own past, completely
     * unrelated grow. The sl_ctx_switch call below then switches the
     * CPU into whatever that garbage points at -- full memory
     * corruption, not a clean crash at the fault site, which is exactly
     * why this surfaced as unrelated-looking corruption (a garbage map/
     * chan/safepoint pointer) far from this function rather than a
     * crash inside it. Root-caused directly: disabling the ticker's own
     * pthread_kill (no real signal ever delivered, everything else
     * unchanged) made concurrent_compute's crashes disappear entirely
     * across repeated runs; re-enabling it reproduced them again. */
    sl_rt_preempt_disable();
    /* Only a frame on t's own stack can grow it: the relocation saves
     * the current sp as t->rsp and copies the stack under it. Code
     * running on the worker's stack (sl_rt_call_on_stack, from the GC
     * slow path) is not on t's stack, and growing from there would
     * resume t on the wrong stack with a scan across unrelated memory.
     * Nothing it calls asks to grow today; this keeps it that way, and
     * sl_rt_need_stack/sl_rt_stack_reserve make the same check before
     * their grow loops so a refused grow cannot spin them. */
    if (!sl_rt_on_task_stack(t)) {
        sl_rt_preempt_enable();
        return;
    }
    void **grower_rsp = sl_rt_tls_grower_rsp();
    uintptr_t top = ((uintptr_t)sl_rt_tls_grower_stack() +
                     sizeof(sl_grower_stack)) & ~(uintptr_t)15;
#if defined(__x86_64__)
    void **sp = (void **)(top - SL_CTX_BLOCK_SIZE);
    sp[0] = NULL;
    sp[1] = NULL;
    sp[2] = (void *)sl_task_grower_entry;
    sp[3] = t;
    sp[4] = NULL;
    sp[5] = NULL;
    sp[6] = (void *)sl_grower_trampoline; /* Tier 11 eighth slice: NOT
        sl_ctx_trampoline -- see sl_grower_trampoline's own comment for
        why reusing the fresh-task-start trampoline here was a real,
        found-under-load counter-corruption bug. */
    *grower_rsp = sp;
#elif defined(__aarch64__)
    unsigned char *base = (unsigned char *)(top - SL_CTX_BLOCK_SIZE);
    void **slot = (void **)base;
    slot[0] = NULL;
    slot[1] = (void *)sl_grower_trampoline; /* see the x86_64 branch's
        own comment just above */
    for (int i = 2; i < 18; i++) slot[i] = NULL;
    slot[18] = (void *)sl_task_grower_entry;
    slot[19] = t;
    *grower_rsp = base;
#endif
#ifdef SL_ASAN
    __sanitizer_start_switch_fiber(&t->asan_fake, sl_rt_tls_grower_stack(),
                                   sizeof(sl_grower_stack));
#endif
    sl_ctx_switch(&t->rsp, *grower_rsp);
    /* resumes here once the grower switches back, i.e. after the
     * grow has fully completed and t->rsp/stack_base/stack_size are
     * already updated */
#ifdef SL_ASAN
    /* Bounds out NULL: it came from the grower, and asan_nat_* must keep
       naming the worker's native stack for the next switch out. */
    __sanitizer_finish_switch_fiber(t->asan_fake, NULL, NULL);
#endif
    sl_rt_preempt_enable();
}

/* Default spawn stacks are SL_TASK_INITIAL_STACK_SIZE (runtime_core.c).
 * OpenSSL init has no slang checkpoint, so TLS paths call
 * sl_rt_need_fat_stack first (16KB). 2KB/8KB as a default overflowed
 * those native chains into the heap. */

#if defined(__has_feature)
#if __has_feature(address_sanitizer)
#define SL_STACK_FREELIST_OFF 1
#endif
#endif
#if defined(__SANITIZE_ADDRESS__) || defined(SL_TSAN)
#define SL_STACK_FREELIST_OFF 1
#endif

#define SL_STACK_FREELIST_MAX 256
#define SL_TASK_CACHE_N 4
static _Thread_local sl_task *sl_task_cache[SL_TASK_CACHE_N];
static _Thread_local int sl_task_cache_n;
/* sl_task_grab runs on the spawning task's stack; sl_task_release only
   on a worker's own (sl_worker_after_switch), so it reads them bare. */
SL_RT_TLS_ADDR_FN(sl_rt_tls_task_cache, sl_task *, sl_task_cache[0])
SL_RT_TLS_ADDR_FN(sl_rt_tls_task_cache_n, int, sl_task_cache_n)
static _Atomic unsigned long long sl_task_cache_hits = 0;
static _Atomic unsigned long long sl_task_cache_miss = 0;

static int sl_task_cache_stat_enabled(void) {
    static _Atomic int cached = -1;
    return sl_rt_env_flag(&cached, "SLANG_TASK_STAT");
}

static void sl_task_cache_stat_dump(void) {
    if (!sl_task_cache_stat_enabled())
        return;
    unsigned long long hits = atomic_load_explicit(&sl_task_cache_hits,
                                                   memory_order_relaxed);
    unsigned long long miss = atomic_load_explicit(&sl_task_cache_miss,
                                                   memory_order_relaxed);
    fprintf(stderr, "slang-task-stat hits=%llu miss=%llu\n", hits, miss);
}

__attribute__((destructor))
static void sl_task_cache_stat_atexit(void) { sl_task_cache_stat_dump(); }
#ifndef SL_STACK_FREELIST_OFF
static sl_task *sl_stack_fl;
static int sl_stack_fl_n;
static pthread_mutex_t sl_stack_fl_mu = PTHREAD_MUTEX_INITIALIZER;
#endif

/* Allocate t's stack buffer and prime it to start running entry(arg)
 * on first switch-in -- called once, by main() (right after
 * sl_gc_register_thread() has pointed sl_rt_current_task at t) and by
 * sl_task_submit (runtime_pool.c, for a brand new task t that is NOT
 * yet -- and may never become -- the calling thread's own current
 * task). Tier 11 third slice: OOM here is a direct exit, not routed
 * through sl_rt_error -- the caller's own sl_rt_current_task is not
 * necessarily t (sl_task_submit calls this for a task some OTHER
 * context is about to enqueue), so sl_rt_error's panic-switch-back
 * would abandon the WRONG task and leave the failed submission's own
 * sl_rt_active_spawns increment (stmt.c's call site) orphaned, never
 * decremented. Matches sl_gc_set_grow/sl_gc_set_rebuild's own existing
 * OOM convention (runtime_gc.c). */
static _Atomic unsigned long long sl_rt_next_task_id = 0;

SL_API void sl_task_stack_init(sl_task *t, void (*entry)(void *), void *arg) {
    t->task_id = atomic_fetch_add_explicit(&sl_rt_next_task_id, 1,
                                           memory_order_relaxed) + 1;
    /* Tier 11 eighth slice: protects the CALLING task (sl_rt_current_task),
     * not t -- for sl_task_submit's own call site (spawn), t is a brand
     * new, not-yet-running task and the CALLER is genuinely executing on
     * its own real stack here, vulnerable to the same malloc/os_unfair_lock
     * class of bug sl_gc_alloc's own bracket exists for. Harmless no-op
     * for program.c's main-task-init call site (there, t IS
     * sl_rt_current_task, self-referentially, before stack_base is even
     * set -- the stack-range veto in sl_preempt_handler already rejects
     * any attempt there regardless, since t->stack_base/size both read
     * as the memset'd zero at that point). */
    if (!t->raw_base) {
        sl_rt_preempt_disable();
        t->stack_size = SL_TASK_INITIAL_STACK_SIZE;
        size_t usable = t->stack_size;
        void *raw = sl_stack_map(&usable);
        if (!raw) {
            fprintf(stderr, "slang: out of memory allocating task stack\n");
            exit(1);
        }
        sl_rt_preempt_enable();
        t->raw_base = raw;
        t->stack_size = usable; /* page-rounded; the unmap length is
                                   derived from it */
        /* One guard page up. Page-aligned, so the old 16-byte
           alignment fudge is unnecessary. */
        t->stack_base = (void *)((char *)raw + sl_stack_page());
    }
    sl_stack_unpoison(t->stack_base, t->stack_size); /* a cached stack's */
    t->recover = NULL; /* a cached task's last protected call ended */
    t->gc_minor_stamp = SL_GC_STAMP_NEVER; /* not idle until it has run */
    sl_ctx_make(t, entry, arg);
    /* Tier 11 eighth slice (async preemption): primed to 1, not 0 --
     * a task's virgin, never-yet-dispatched first stint has a real,
     * empirically-reproduced vulnerable window of its own (standalone
     * spike, Bug 2: main's/a worker's OWN dispatch sl_ctx_switch moves
     * rsp onto this task's stack several instructions before the
     * matching pop sequence completes and real task code starts
     * running -- during those instructions sl_rt_current_task already
     * points at t and sp genuinely is within t's stack range, so
     * neither veto in sl_preempt_handler catches it. Every SUBSEQUENT
     * dispatch is naturally covered, because a previously-preempted
     * task's preempt_disable_depth is still held elevated at that
     * exact point -- only the never-preempted-yet case starts at the
     * calloc-equivalent 0 this memset already produces, which is
     * exactly the gap. Released by sl_preempt_release_initial_disable,
     * called from sl_ctx_trampoline below as this task's own first
     * action, before entry(arg) ever runs -- mirrors exactly how a
     * resumed task's own bracket stays held until the trampoline's
     * tail (pkg's async-preempt trampoline, not this one) explicitly
     * releases it. */
    t->preempt_disable_depth = 1;
#ifdef SL_TSAN
    if (!t->tsan_fiber)
        t->tsan_fiber = __tsan_create_fiber(0);
    atomic_store_explicit(&t->tsan_switching, 0, memory_order_relaxed);
    SL_TSAN_RELEASE(t);
#endif
}

static sl_task *sl_task_grab(void) {
    sl_task *t = NULL;
    /* Bracketed: the cache is this worker's, and its worker pushes to it
       in sl_task_release. A spawner preempted mid-pop and resumed on
       another worker would finish the pop on a cache that worker is
       pushing to, and two spawns could share one sl_task. */
    sl_rt_preempt_disable();
    int *cache_n = sl_rt_tls_task_cache_n();
    if (*cache_n > 0)
        t = sl_rt_tls_task_cache()[--*cache_n];
    sl_rt_preempt_enable();
    if (t) {
        void *raw = t->raw_base;
        void *base = t->stack_base;
        size_t sz = t->stack_size;
        memset(t, 0, sizeof(*t));
        t->raw_base = raw;
        t->stack_base = base;
        t->stack_size = sz;
        if (sl_task_cache_stat_enabled())
            atomic_fetch_add_explicit(&sl_task_cache_hits, 1,
                                      memory_order_relaxed);
        return t;
    }
#ifndef SL_STACK_FREELIST_OFF
    sl_rt_preempt_disable();
    pthread_mutex_lock(&sl_stack_fl_mu);
    if (sl_stack_fl) {
        t = sl_stack_fl;
        sl_stack_fl = t->next;
        sl_stack_fl_n--;
    }
    pthread_mutex_unlock(&sl_stack_fl_mu);
    sl_rt_preempt_enable();
    if (t) {
        void *raw = t->raw_base;
        void *base = t->stack_base;
        size_t sz = t->stack_size;
        memset(t, 0, sizeof(*t));
        t->raw_base = raw;
        t->stack_base = base;
        t->stack_size = sz;
        if (sl_task_cache_stat_enabled())
            atomic_fetch_add_explicit(&sl_task_cache_hits, 1,
                                      memory_order_relaxed);
        return t;
    }
#endif
    if (sl_task_cache_stat_enabled())
        atomic_fetch_add_explicit(&sl_task_cache_miss, 1,
                                  memory_order_relaxed);
    sl_rt_preempt_disable();
    t = (sl_task *)malloc(sizeof(sl_task));
    sl_rt_preempt_enable();
    if (!t) {
        fprintf(stderr, "slang: out of memory submitting task\n");
        exit(1);
    }
    memset(t, 0, sizeof(*t));
    return t;
}

static sl_task *sl_task_acquire(void (*entry)(void *), void *arg) {
    sl_task *t = sl_task_grab();
    sl_task_stack_init(t, entry, arg);
    return t;
}

static void sl_task_release(sl_task *t) {
    if (t->entry_arg_owned)
        free(t->entry_arg);
#ifdef SL_TSAN
    if (t->tsan_fiber) {
        __tsan_destroy_fiber(t->tsan_fiber);
        t->tsan_fiber = NULL;
    }
    sl_stack_unmap(t->raw_base, t->stack_size);
    free(t);
    return;
#endif
    if (t->grows_seen == 0 && t->stack_size == SL_TASK_INITIAL_STACK_SIZE &&
        sl_task_cache_n < SL_TASK_CACHE_N) {
        sl_task_cache[sl_task_cache_n++] = t;
        return;
    }
#ifndef SL_STACK_FREELIST_OFF
    if (t->grows_seen == 0 && t->stack_size == SL_TASK_INITIAL_STACK_SIZE) {
        sl_rt_preempt_disable();
        pthread_mutex_lock(&sl_stack_fl_mu);
        if (sl_stack_fl_n < SL_STACK_FREELIST_MAX) {
            t->next = sl_stack_fl;
            sl_stack_fl = t;
            sl_stack_fl_n++;
            pthread_mutex_unlock(&sl_stack_fl_mu);
            sl_rt_preempt_enable();
            return;
        }
        pthread_mutex_unlock(&sl_stack_fl_mu);
        sl_rt_preempt_enable();
    }
#endif
    sl_stack_unmap(t->raw_base, t->stack_size);
    free(t);
}

/* Tier 11 eighth slice: called once, from sl_ctx_trampoline (below),
 * as literally the first thing that runs on a task's own stack --
 * releases the initial disable_depth=1 sl_task_stack_init primed
 * above. sl_rt_current_task is already correctly set by whoever
 * dispatched this task (sl_worker_run_loop, or main's own one-off
 * switch-in, program.c) before the switch that landed us here. */
__attribute__((used)) void sl_preempt_release_initial_disable(void) {
    sl_task *t = SL_RT_TLS_CUR();
    SL_ASAN_TASK_RESUMED(t); /* a fresh task's first instructions */
    atomic_fetch_sub_explicit(&t->preempt_disable_depth,
                               1, memory_order_acq_rel);
}

/* Tier 11 eighth slice: the trampoline's own three C helpers -- called
 * from the asm above, deliberately NOT static, same reasoning as
 * sl_preempt_release_initial_disable's own comment (invisible to the
 * C compiler's call-graph analysis, a static definition is dead code
 * to the optimizer at -O2). sl_task_yield_now is forward-declared in
 * runtime_core.c (RUNTIME[]), defined for real in runtime_pool.c,
 * emitted after this file -- same established cross-file pattern
 * every other park/resume/yield primitive already uses. */
__attribute__((used)) void sl_preempt_yield(void) {
    sl_task *t = SL_RT_TLS_CUR();
    t->async_preempted = 1;
    if (sl_sched_stat_enabled() && sl_rt_call_misalign() != 0)
        atomic_fetch_add_explicit(&sl_sched_stat_preempt_misaligned, 1,
                                  memory_order_relaxed);
    sl_task_yield_now(); /* existing, unmodified -- sets t->preempted=1,
        calls sl_ctx_switch(&t->rsp, sl_rt_native_rsp). Resuming this
        call is exactly what makes the trampoline fall through to its
        restore half; sl_task_yield_now's OWN preempt_disable_depth
        bracket (runtime_pool.c) nests correctly inside the one
        sl_preempt_handler already opened -- see the plan's own
        derivation for why this composes rather than conflicts. */
    /* Retire the flag HERE, on resume -- not in sl_worker_after_switch
     * (runtime_pool.c), which is where an earlier version of this slice
     * cleared it and thereby made sl_gc_collect's conservative scan
     * (runtime_gc.c) dead code without changing a single line of the
     * collector. The set/clear pair has to bracket the SUSPENSION, not
     * the stint: async_preempted's one reader is the run-queue walk,
     * which only ever looks at tasks that are queued, i.e. exactly the
     * stretch between the sl_task_yield_now call above and this line.
     * sl_worker_after_switch clears t->preempted one line before it
     * pushes t onto that queue, so clearing async_preempted alongside it
     * meant the walk saw 0 for every task, every time -- confirmed by
     * counting the walk's own conservative-scan branch directly under
     * concurrent_compute (0 hits / ~390 queued tasks per collection
     * before, 23-30 after). What that silently removed is the ONLY
     * cover for the alloc-to-store gap: a signal landing between
     * sl_gc_alloc returning a fresh pointer and generated code storing
     * it somewhere the precise safepoint chain names. Root-caused from a
     * live hang (lldb attach, bt all): a spawned task looping
     * essentially forever inside count_primes_range with work_n =
     * 0x0001010001000101 and a garbage `results` channel pointer -- its
     * whole sl_spawn_args_* struct swept out from under the spawn loop,
     * which allocates it and then holds it ONLY in a plain C local
     * across sl_task_submit, named by no bracket's roots array (nothing
     * on that path checks in, so cooperatively that gap is unreachable
     * -- which is precisely why the compiler is allowed to leave it
     * unrooted, and precisely why async preemption needs the
     * conservative scan to cover it). Reinstating the scan took
     * concurrent_compute at 5,000 tasks from 1/10 clean runs to 0
     * crashes across repeated batches.
     *
     * Safe to write plainly, with no lock and no atomic: t is RUNNING
     * again by the time this line executes (the run-queue walk reads the
     * flag only under sl_global_runq.mu, and t left that queue before
     * being dispatched), and t cannot be re-preempted between the resume
     * and here -- preempt_disable_depth is still held elevated by
     * sl_preempt_handler's own increment until the trampoline's tail
     * releases it, well after this returns. Reading sl_rt_current_task
     * fresh rather than reusing t above is deliberate: identical value
     * (a task's identity never changes), but this side of the yield is
     * running on a DIFFERENT OS thread in the common case, and the habit
     * of not carrying anything across the switch is what keeps the
     * thread-local-vs-task-local distinction honest here. */
    sl_rt_cur()->async_preempted = 0;
    /* Publish that an async suspension just ENDED. Everything that reads
     * a _Thread_local from preemptible code validates itself against this
     * counter (sl_rt_cur, runtime_core.c) -- a read that straddled this
     * point was resolved against the OLD worker's thread-local storage
     * and must be redone. Bumped here rather than in sl_preempt_handler
     * because here is on the FAR side of the migration: the task is
     * running again, on whichever worker picked it up, and has not yet
     * returned to the instruction it was interrupted at (the trampoline's
     * register restore and final jmp are still ahead of us), so any
     * interrupted read is guaranteed to observe the new value when it
     * completes. release, pairing with sl_rt_cur's seq_cst loads. */
    atomic_fetch_add_explicit(&sl_rt_async_epoch, 1, memory_order_release);
}

__attribute__((used)) void *sl_preempt_get_orig_pc(void) {
    return sl_rt_current_task->async_orig_pc;
}

__attribute__((used)) void *sl_preempt_get_disable_depth_ptr(void) {
    return (void *)&sl_rt_current_task->preempt_disable_depth;
}

