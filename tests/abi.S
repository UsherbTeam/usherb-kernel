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
    ud2                          /* Bash must receive SIGILL child status */
fail:
    movl $60, %eax
    movl $1, %edi
    syscall
.section .note.GNU-stack,"",@progbits
