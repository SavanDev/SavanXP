.text

.global x86_64_syscall_entry
.global x86_64_timer_entry
.global x86_64_reschedule_entry
.global _ZN4arch14resume_contextEPN7process12SavedContextEm

/*
 * Entry with a context: saves the registers as a process::SavedContext,
 * calls the handler with a pointer to it and resumes whatever context the
 * handler returns, which may be another process's on another kernel stack.
 *
 * savanxp_kernel_enter marks this core inside the kernel and syncs its TLB
 * (smp::enter_kernel), then takes the kernel lock (smp::lock_kernel) before
 * the handler. Its counterpart, savanxp_kernel_leave, releases the lock and
 * marks the core outside AFTER `movq %rax, %rsp`, already on the stack of
 * the process being resumed. Releasing it earlier, still on the outgoing process's stack, would
 * let another core resume that process: its system calls would land at the
 * top of that same stack, over the frames this core is still using.
 *
 * IF=0 from end to end (interrupt gates), so taking and releasing the lock
 * here opens no window on this core. Clobbering the volatile registers in the
 * calls does not matter: all of them come back from the frame.
 */
.macro CONTEXT_ENTRY name, handler, door
\name:
    cld
    /* Close the user-access window ring 3 may have left open (RFLAGS.AC).
     * Only with SMAP: without it `clac` is #UD. iretq restores the caller's. */
    cmpb $0, _ZN4arch14g_smap_enabledE(%rip)
    je 1f
    clac
1:
    pushq %rax
    pushq %rbx
    pushq %rcx
    pushq %rdx
    pushq %rbp
    pushq %rdi
    pushq %rsi
    pushq %r8
    pushq %r9
    pushq %r10
    pushq %r11
    pushq %r12
    pushq %r13
    pushq %r14
    pushq %r15
    subq $8, %rsp
    movl $\door, %edi
    call savanxp_kernel_enter
    leaq 8(%rsp), %rdi
    call \handler
    movq %rax, %rsp
    subq $8, %rsp
    call savanxp_kernel_leave
    addq $8, %rsp
    popq %r15
    popq %r14
    popq %r13
    popq %r12
    popq %r11
    popq %r10
    popq %r9
    popq %r8
    popq %rsi
    popq %rdi
    popq %rbp
    popq %rdx
    popq %rcx
    popq %rbx
    popq %rax
    iretq
.endm

/*
 * Syscall entry without the big kernel lock at the door (SMP_ROADMAP.md,
 * phase 5): savanxp_syscall_enter marks this core inside the kernel and syncs
 * its TLB, leaving handle_syscall() to decide whether the call needs the big
 * kernel lock or runs with fine-grained locks only. savanxp_kernel_leave
 * clears the outgoing thread's on_cpu flag after `movq %rax, %rsp`, releases
 * the big kernel lock if it was taken, and marks this core outside.
 */
.macro SYSCALL_ENTRY name, handler
\name:
    cld
    cmpb $0, _ZN4arch14g_smap_enabledE(%rip)
    je 1f
    clac
1:
    pushq %rax
    pushq %rbx
    pushq %rcx
    pushq %rdx
    pushq %rbp
    pushq %rdi
    pushq %rsi
    pushq %r8
    pushq %r9
    pushq %r10
    pushq %r11
    pushq %r12
    pushq %r13
    pushq %r14
    pushq %r15
    subq $8, %rsp
    call savanxp_syscall_enter
    leaq 8(%rsp), %rdi
    call \handler
    movq %rax, %rsp
    subq $8, %rsp
    call savanxp_kernel_leave
    addq $8, %rsp
    popq %r15
    popq %r14
    popq %r13
    popq %r12
    popq %r11
    popq %r10
    popq %r9
    popq %r8
    popq %rsi
    popq %rdi
    popq %rbp
    popq %rdx
    popq %rcx
    popq %rbx
    popq %rax
    iretq
.endm

/* The third argument is the smp::Door the lock is counted against. */
SYSCALL_ENTRY x86_64_syscall_entry, savanxp_handle_syscall
CONTEXT_ENTRY x86_64_timer_entry, savanxp_handle_timer_interrupt, 1
CONTEXT_ENTRY x86_64_reschedule_entry, savanxp_handle_reschedule_ipi, 2

/*
 * Invalid opcode (#UD, no error code). From ring 3 it may be a system call:
 * with EFER.SCE clear the `syscall` instruction lands here, and the handler
 * needs the whole context to dispatch it or to end the process. From ring 0
 * it is a kernel bug and goes, stack untouched, to the ordinary exception
 * handler: this stub must not take the kernel lock there, since the faulting
 * code may already hold it. CS is at 8(%rsp), above the saved RIP.
 */
.global x86_64_invalid_opcode_entry
x86_64_invalid_opcode_entry:
    testb $3, 8(%rsp)
    jnz x86_64_invalid_opcode_user
    jmp *savanxp_invalid_opcode_kernel(%rip)
CONTEXT_ENTRY x86_64_invalid_opcode_user, savanxp_handle_invalid_opcode, 4

/*
 * arch::resume_context(context, cr3): leave the kernel for a context without
 * having entered through one of the stubs above (the first process on each
 * core, or the return from terminate_current). It is always called with the
 * kernel lock held, and releases it the way they do: only once on the new
 * stack. The label is the C++ mangled name of that declaration in
 * include/arch/x86_64/cpu.hpp.
 */
_ZN4arch14resume_contextEPN7process12SavedContextEm:
    movq %rsi, %cr3
    movq %rdi, %rsp
    subq $8, %rsp
    call savanxp_kernel_leave
    addq $8, %rsp
    popq %r15
    popq %r14
    popq %r13
    popq %r12
    popq %r11
    popq %r10
    popq %r9
    popq %r8
    popq %rsi
    popq %rdi
    popq %rbp
    popq %rdx
    popq %rcx
    popq %rbx
    popq %rax
    iretq
