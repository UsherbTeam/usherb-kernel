/* SPDX-License-Identifier: GPL-2.0-only */
/* BIOS El Torito loads the complete image at 0000:7c00. */
.section .boot,"ax",@progbits
.code16
.global _start
_start:
    cli
    ljmp $0, $real_mode
real_mode:
    xorw %ax, %ax
    movw %ax, %ss
    movw $0x7c00, %sp
    movw $3, %ax                 /* standard 80x25 color text mode */
    int $0x10
    cli
    cld
    xorl %eax, %eax
    movw %ax, %ds
    movw %ax, %es

    /* Identity map the first 2 MiB with one large page.
       The three tables occupy 0x1000..0x3fff below the boot stack. */
    movw $0x1000, %di
    movw $3072, %cx
    rep stosl
    movl $0x2003, 0x1000
    movl $0x3003, 0x2000
    movl $0x0083, 0x3000

    inb $0x92, %al
    orb $2, %al
    andb $0xfe, %al
    outb %al, $0x92

    movl %cr4, %eax
    orl $0x20, %eax              /* PAE */
    movl %eax, %cr4
    movl $0x1000, %eax
    movl %eax, %cr3
    movl $0xc0000080, %ecx
    rdmsr
    orl $0x100, %eax             /* EFER.LME */
    wrmsr
    lgdt gdt_pointer
    movl %cr0, %eax
    orl $0x80000001, %eax        /* paging + protected mode */
    movl %eax, %cr0
    ljmp $8, $long_mode

.balign 8
gdt:
    .quad 0
    .quad 0x00af9a000000ffff
    .quad 0x00cf92000000ffff
gdt_pointer:
    .word gdt_pointer - gdt - 1
    .long gdt

.code64
long_mode:
    movw $16, %ax
    movw %ax, %ds
    movw %ax, %es
    movw %ax, %ss
    movl $0x80000, %esp
    xorl %ebp, %ebp
    leaq bss_start(%rip), %rdi
    leaq bss_end(%rip), %rcx
    subq %rdi, %rcx
    xorl %eax, %eax
    rep stosb
    call kernel_main
    jmp machine_halt

/* The console polls device buffers after waking. IRQs never run C code. */
.global irq_wake
irq_wake:
    pushq %rax
    movb $0x20, %al
    outb %al, $0x20
    popq %rax
    iretq

.global cpu_fault
cpu_fault:
    cli
    cld
    movl $0x80000, %esp
    call report_fault
    jmp machine_halt

.org 510
.word 0xaa55
.section .note.GNU-stack,"",@progbits
