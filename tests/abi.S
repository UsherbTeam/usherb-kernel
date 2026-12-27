/* SPDX-License-Identifier: GPL-2.0-only */
/* Test-only Linux x86-64 child. Not included on the release ISO. */
.global _start
.text
_start:
    pushq $1
    movq %rsp, %rdi
    movl $129, %esi              /* FUTEX_WAKE_PRIVATE */
    movl $1, %edx
    movl $202, %eax
    syscall
    testq %rax, %rax
    jne fail
    movl $128, %esi              /* FUTEX_WAIT_PRIVATE, value mismatch */
    xorl %edx, %edx
    xorl %r10d, %r10d
    movl $202, %eax
    syscall
    cmpq $-11, %rax
    jne fail

    subq $160, %rsp
    movq $-1, 8(%rsp)
    xorl %edi, %edi
    movl $128, %esi
    movq %rsp, %rdx
    movl $204, %eax              /* sched_getaffinity: only CPU 0 */
    syscall
    cmpq $8, %rax
    jne fail
    cmpq $1, (%rsp)
    jne fail
    cmpq $-1, 8(%rsp)            /* preserve bytes beyond returned mask */
    jne fail
    movl $4, %esi
    movl $204, %eax
    syscall
    cmpq $-22, %rax
    jne fail

    leaq 8(%rsp), %rdi
    leaq 12(%rsp), %rsi
    xorl %edx, %edx
    movl $309, %eax              /* getcpu */
    syscall
    testq %rax, %rax
    jne fail
    cmpq $0, 8(%rsp)
    jne fail

    movq $-1, 144(%rsp)
    xorl %edi, %edi
    movq %rsp, %rsi
    movl $98, %eax               /* getrusage(RUSAGE_SELF) */
    syscall
    testq %rax, %rax
    jne fail
    cmpq $0, 32(%rsp)            /* at least the child's stack is dirty */
    jle fail
    cmpq $196608, 32(%rsp)       /* 192 MiB in KiB */
    ja fail
    cmpq $-1, 144(%rsp)
    jne fail
    movl $2, %edi                /* invalid selector */
    movl $98, %eax
    syscall
    cmpq $-22, %rax
    jne fail

    movl $1, %edi
    movq %rsp, %rsi
    movl $229, %eax              /* clock_getres(CLOCK_MONOTONIC) */
    syscall
    testq %rax, %rax
    jne fail
    cmpq $0, (%rsp)
    jne fail
    cmpq $1000000, 8(%rsp)
    jne fail
    call monotonic
    movq %rax, %r12
    movq $0, (%rsp)
    movq $60000000, 8(%rsp)      /* cross one PIT wakeup, even offline */
    movq %rsp, %rdi
    xorl %esi, %esi
    movl $35, %eax               /* nanosleep */
    syscall
    testq %rax, %rax
    jne fail
    call monotonic
    addq $60000000, %r12
    cmpq %r12, %rax
    jb fail

    movq %rax, %r12
    movq $0, (%rsp)
    movq $2000000, 8(%rsp)
    xorl %edi, %edi              /* CLOCK_REALTIME, relative */
    xorl %esi, %esi
    movq %rsp, %rdx
    xorl %r10d, %r10d
    movl $230, %eax              /* clock_nanosleep */
    syscall
    testq %rax, %rax
    jne fail
    call monotonic
    addq $2000000, %r12
    cmpq %r12, %rax
    jb fail

    movl $1, %edi                /* CLOCK_MONOTONIC */
    movl $1, %esi                /* TIMER_ABSTIME: just measured, already due */
    movq %rsp, %rdx
    movl $230, %eax
    syscall
    testq %rax, %rax
    jne fail
    movq $1000000000, 8(%rsp)    /* invalid nanoseconds */
    movl $230, %eax
    syscall
    cmpq $-22, %rax
    jne fail
    ud2                          /* Bash must receive SIGILL child status */

monotonic:
    movl $1, %edi
    leaq 8(%rsp), %rsi           /* caller's buffer above the return address */
    movl $228, %eax
    syscall
    testq %rax, %rax
    jne fail
    cmpq $1000000000, 16(%rsp)
    jae fail
    imulq $1000000000, 8(%rsp), %rax
    addq 16(%rsp), %rax
    ret

fail:
    movl $60, %eax
    movl $1, %edi
    syscall
.section .note.GNU-stack,"",@progbits
