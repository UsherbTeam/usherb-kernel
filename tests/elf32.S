/* SPDX-License-Identifier: GPL-2.0-only */
/* GNU as --32, ld -m elf_i386. No libc, interpreter or kernel test hooks. */
.code32
.section .text
.global _start
.type _start, @function
_start:
    testl %edx, %edx             /* no dynamic linker finalizer */
    jnz .Lfail
    testl $15, %esp
    jnz .Lfail
    movw %cs, %ax
    andl $3, %eax
    cmpl $3, %eax
    jne .Lfail
    pushfl
    popl %eax
    andl $0x3200, %eax          /* interrupts enabled, IOPL zero */
    cmpl $0x200, %eax
    jne .Lfail

    /* argc, argv[], NULL, envp[], NULL, auxv as pairs of 32-bit words. */
    movl (%esp), %eax
    testl %eax, %eax
    jz .Lfail
    cmpl $2, %eax
    ja .Lfail
    cmpl $0, 4(%esp,%eax,4)
    jne .Lfail
    leal 8(%esp,%eax,4), %esi
.Lenv:
    lodsl
    testl %eax, %eax
    jnz .Lenv
    xorl %edi, %edi
.Laux:
    lodsl
    testl %eax, %eax
    jz .Laux_done
    movl (%esi), %ebx
    addl $4, %esi
    cmpl $3, %eax
    jne .Lphent
    cmpl $1, (%ebx)              /* first phdr is a PT_LOAD */
    jne .Lfail
    orl $1, %edi
.Lphent:
    cmpl $4, %eax
    jne .Lpagesz
    cmpl $32, %ebx
    jne .Lfail
    orl $2, %edi
.Lpagesz:
    cmpl $6, %eax
    jne .Lentry
    cmpl $4096, %ebx
    jne .Lfail
    orl $4, %edi
.Lentry:
    cmpl $9, %eax
    jne .Laux
    cmpl $_start, %ebx
    jne .Lfail
    orl $8, %edi
    jmp .Laux
.Laux_done:
    cmpl $15, %edi
    jne .Lfail
    cmpl $0, scratch
    jne .Lfail
    movl $0x1234, scratch

    /* Unknown numbers stay in the i386 table. Verify read/write range
       checks, including rejection of a read into the text segment. */
    movl $0x7fffffff, %eax
    int $0x80
    cmpl $-38, %eax
    jne .Lfail
    movl $4, %eax
    movl $1, %ebx
    xorl %ecx, %ecx
    movl $1, %edx
    int $0x80
    cmpl $-14, %eax
    jne .Lfail
    movl $3, %eax
    xorl %ebx, %ebx
    movl $_start, %ecx
    int $0x80
    cmpl $-14, %eax
    jne .Lfail

    /* Exercise the common timer/scheduler return frame. */
    movl $0x12345678, %ebp
    movl $5, %edi
.Lyield:
    movl $158, %eax
    int $0x80
    testl %eax, %eax
    jnz .Lfail
    cmpl $0x12345678, %ebp
    jne .Lfail
    decl %edi
    jnz .Lyield
    cmpl $0x1234, scratch
    jne .Lfail

    cmpl $1, (%esp)
    je .Lsuccess
    movl 8(%esp), %esi
    cmpw $0x0078, (%esi)        /* argv[1] = "x" */
    jne .Lfail
    movl 16(%esp), %esi
    cmpl $0x00313d54, (%esi)    /* envp[0] = "T=1" */
    jne .Lfail
    movl $3, %eax
    xorl %ebx, %ebx
    movl $scratch, %ecx
    movl $1, %edx
    int $0x80
    cmpl $1, %eax
    jne .Lfail
    cmpb $0x71, scratch
    jne .Lfail
    movl $42, %ebx
    movl $252, %eax
    int $0x80
    ud2

.Lsuccess:
    movl $4, %eax
    movl $1, %ebx
    movl $message, %ecx
    movl $message_size, %edx
    int $0x80
    cmpl $message_size, %eax
    jne .Lfail
    xorl %ebx, %ebx
    jmp .Lexit
.Lfail:
    movl $91, %ebx
.Lexit:
    movl $1, %eax
    int $0x80
    ud2
.size _start, . - _start

.section .rodata
message: .ascii "elf32test OK\n"
.set message_size, . - message
.section .bss
.balign 4
scratch: .skip 4
.section .note.GNU-stack,"",@progbits
