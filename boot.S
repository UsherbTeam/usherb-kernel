/* SPDX-License-Identifier: GPL-2.0-only */
#include "arch.h"
.set MB_MAGIC, 0x1badb002
.set MB_FLAGS, 3                  /* align modules and supply memory sizes */
.set MODULE_COPY, 196*1024*1024
.set MAX_MODULE, 8*1024*1024
.set PACKAGE_COPY, 352*1024*1024
.set MAX_PACKAGE, 128*1024*1024
#ifdef NATIVE_DESKTOP
.global native_desktop
.set native_desktop, 1            /* select the high .bss layout in link.ld */
.set E820_COPY, 510*1024*1024
.set MEM_MIB, NATIVE_DISK_END_MIB                /* includes supervisor app disk at 2048..2880 MiB */
#else
.set MEM_MIB, 2016
#endif

.section .multiboot,"a",@progbits
.balign 4
.long MB_MAGIC, MB_FLAGS, -(MB_MAGIC + MB_FLAGS)

.section .boot,"ax",@progbits
.code32
/* No stack or BSS yet. Move ECX bytes ESI -> EDI, clobbering EAX. */
.macro move_module
    cmpl %esi, %edi
    jbe .Lforward\@
    leal (%esi,%ecx), %eax
    cmpl %eax, %edi
    jae .Lforward\@
    leal -1(%esi,%ecx), %esi
    leal -1(%edi,%ecx), %edi
    std
.Lforward\@:
    rep movsb
    cld
.endm

.global _start
_start:
    cli
    cld
    /* Read both Multiboot descriptors before moving anything. GRUB gives
       us flat data segments, but its own stack and tables may not survive. */
    cmpl $0x2badb002, %eax
    jne .Lbad
    movl (%ebx), %eax
    andl $9, %eax
    cmpl $9, %eax
    jne .Lbad
    movl 8(%ebx), %eax
    cmpl $((MEM_MIB - 1) * 1024), %eax
    jae .Lram_ok
    /* Do not touch the runtime arenas on VMs configured for older releases. */
    movl $.Lram_msg, %esi
    movl $0xb8000, %edi
    movb $0x4f, %ah
.Lram_char:
    lodsb
    testb %al, %al
    jz .Lram_halt
    stosw
    jmp .Lram_char
.Lram_halt:
    hlt
    jmp .Lram_halt
.Lram_msg:
#ifdef NATIVE_DESKTOP
    .asciz "Usherb native desktop needs 3 GiB RAM. Set VM memory to 3072 MiB."
#else
    .asciz "Usherb needs 2 GiB RAM. Use run.sh or set the VM memory to 2048 MiB."
#endif
.Lram_ok:
    addl $1024, %eax
    shll $10, %eax                /* end of contiguous RAM below the PCI hole */
#ifdef NATIVE_DESKTOP
    /* Save a bounded Multiboot memory map before replacing GRUB memory.
       Without a valid map the native allocator uses low memory only. */
    movl $0, E820_COPY
    testl $0x40, (%ebx)
    jz .Lno_map
    movl 44(%ebx), %ecx
    cmpl $65536, %ecx
    ja .Lno_map
    movl 48(%ebx), %esi
    cmpl $0x500, %esi
    jb .Lno_map
    movl %eax, %edi
    subl %ecx, %edi
    cmpl %edi, %esi
    ja .Lno_map
    movl $(E820_COPY+4), %edi
    movl %ecx, E820_COPY
    rep movsb
.Lno_map:
#endif
    cmpl $1, 20(%ebx)
    jb .Lbad
    cmpl $2, 20(%ebx)
    ja .Lbad
    movl 24(%ebx), %edx
    testl %edx, %edx
    jz .Lbad
    leal -32(%eax), %ecx
    cmpl %ecx, %edx
    ja .Lbad
    movl (%edx), %esi
    movl 4(%edx), %ebp
    cmpl $(152*1024*1024), %ebp
    ja .Lbad
    cmpl %esi, %ebp
    jbe .Lbad
    subl %esi, %ebp
    cmpl $MAX_MODULE, %ebp
    ja .Lbad
    cmpl $2, 20(%ebx)
    je .Lsecond
    xorl %ebx, %ebx
    xorl %edx, %edx
    jmp .Lbash

.Lsecond:
    movl 20(%edx), %ebx
    movl 16(%edx), %edx
    testl %edx, %edx
    jz .Lbad
    cmpl $(152*1024*1024), %ebx
    ja .Lbad
    cmpl %edx, %ebx
    jbe .Lbad
    subl %edx, %ebx
    cmpl $MAX_PACKAGE, %ebx
    ja .Lbad
    /* Both input ranges end below 152 MiB, before either destination.
       Bash stays immediately above the stack, the archive above shared RAM. */
.Lbash:
    movl $MODULE_COPY, %edi
    movl %ebp, %ecx
    move_module
    testl %edx, %edx
    jz .Lclear
    movl %edx, %esi
    movl $PACKAGE_COPY, %edi
    movl %ebx, %ecx
    move_module
    jmp .Lclear
.Lbad:
#ifdef NATIVE_DESKTOP
    movl $0, E820_COPY
#endif
    xorl %ebp, %ebp
    xorl %ebx, %ebx
.Lclear:
    movl $bss_start, %edi
    movl $bss_end, %ecx
    subl %edi, %ecx
    xorl %eax, %eax
    rep stosb
    movl %ebp, bash_bytes
    movl %ebx, package_bytes

    /* Clear per-task and IPC metadata, even on a warm reboot. */
    movl $(304*1024*1024), %edi
    movl $(16*1024*1024/4), %ecx
    rep stosl

#ifdef NATIVE_DESKTOP
    /* .bss [500,504), scheduler and exec [504,510). VFS clears
       the IPC and Home caches separately. Keep the 510 MiB E820 copy untouched. */
    movl $(500*1024*1024), %edi
    movl $(10*1024*1024/4), %ecx
    rep stosl
    /* Match SPACE_BASE and SPACE_LIMIT in runtime.c. */
    movl $(NATIVE_SPACES_MIB*1024*1024), %edi
    movl $(NATIVE_SPACES_SIZE_MIB*1024*1024/4), %ecx
    rep stosl
    movl $(NATIVE_NET_MIB*1024*1024), %edi
    movl $(NATIVE_NET_SIZE_MIB*1024*1024/4), %ecx
    rep stosl
#endif

    /* Leave 320..352 MiB for shared mappings, SVGA FIFO and NIC MMIO.
       The second directory also holds the user framebuffer (2016..2032
       MiB). Its RAM pages and kernel VRAM alias remain supervisor-only
       in their individual directory entries. */
    movl $(pdpt+7), pml4
    movl $(pd+7), pdpt
    movl $(pd+4096+7), pdpt+8
#ifdef NATIVE_DESKTOP
    /* The cache still uses physical 2048..2880 MiB. Keep its only
       mapping supervisor-only, out of the i386 virtual address space. */
    movl $(pd+8192+3), pdpt+8*NATIVE_DISK_ALIAS_GIB
#endif
    xorl %ecx, %ecx
.Lpage:
#ifdef NATIVE_DESKTOP
    /* Leave FB_USER and the private amd64 low window unmapped. */
    cmpl $1024, %ecx
    jae .Lidentity
    cmpl $1008, %ecx
    jae .Lnext
#endif
    cmpl $160, %ecx
    jb .Lidentity
    cmpl $176, %ecx
    jb .Lnext
.Lidentity:
    movl %ecx, %eax
    shll $21, %eax
    orl $0x83, %eax
    cmpl $2, %ecx
    jb .Lstore
    cmpl $98, %ecx
    jae .Lstore
    orl $4, %eax
.Lstore:
    movl %eax, pd(,%ecx,8)
.Lnext:
    incl %ecx
    cmpl $(MEM_MIB / 2), %ecx
    jb .Lpage

    movl $0x620, %eax            /* PAE, OSFXSR and OSXMMEXCPT */
    movl %eax, %cr4
    movl $pml4, %eax
    movl %eax, %cr3
    movl $0x80000001, %eax
    cpuid
    movl %edx, %ebx
    movl $0xc0000080, %ecx
    rdmsr
    orl $0x101, %eax             /* SYSCALL and long mode */
    testl $0x00100000, %ebx
    jz .Lno_nx
    orl $0x800, %eax             /* EFER.NXE where available */
.Lno_nx:
    wrmsr
    lgdt gdt_pointer
    movl %cr0, %eax
    andl $0xfffefff3, %eax       /* clear WP, EM and TS */
    orl $0x80000023, %eax        /* paging, NE, MP, PE */
    movl %eax, %cr0
    ljmp $8, $long_mode

.code64
long_mode:
    movw $16, %ax
    movw %ax, %ds
    movw %ax, %es
    movw %ax, %ss
    leaq stack_top(%rip), %rsp
    xorl %ebp, %ebp
    fninit
    ldmxcsr mxcsr_default(%rip)

    /* TSS.RSP0 is used on ring transitions through interrupt gates. */
    movq %rsp, tss+4(%rip)
    movw $104, tss+102(%rip)
    movl $tss, %eax
    movw %ax, tss_desc+2(%rip)
    shrl $16, %eax
    movb %al, tss_desc+4(%rip)   /* TSS is below 4 MiB */
    movw $40, %ax
    ltr %ax

    movl $0xc0000081, %ecx       /* STAR: kernel CS=8, user CS=0x23 */
    movl $0x00100008, %edx
    xorl %eax, %eax
    wrmsr
    incl %ecx                    /* LSTAR */
    movl $syscall_entry, %eax
    xorl %edx, %edx
    wrmsr
#ifdef NATIVE_DESKTOP
    /* AMD also implements SYSCALL from compatibility mode. It is not
       the int 0x80 ABI: point CSTAR at a safe ENOSYS return. Intel has
       no such entry and does not need an access to this MSR. */
    xorl %eax, %eax
    cpuid
    cmpl $0x756e6547, %ebx       /* GenuineIntel */
    jne .Lcstar
    cmpl $0x49656e69, %edx
    jne .Lcstar
    cmpl $0x6c65746e, %ecx
    je .Lno_cstar
.Lcstar:
    movl $0xc0000083, %ecx
    movl $compat_no_syscall, %eax
    xorl %edx, %edx
    wrmsr
.Lno_cstar:
    /* No i386 vDSO or SYSENTER thunk. Disable any inherited SYSENTER
       target on processors which implement the SEP MSRs. */
    movl $1, %eax
    cpuid
    testl $(1 << 11), %edx
    jz .Lno_sep
    movl $0x174, %ecx
    xorl %eax, %eax
    xorl %edx, %edx
    wrmsr
.Lno_sep:
    xorl %edx, %edx
#endif
    movl $0xc0000084, %ecx       /* FMASK: discard DF, TF, IF, AC, ... */
    movl $0x77700, %eax
    wrmsr
    call kernel_main
    jmp machine_halt

#ifdef NATIVE_DESKTOP
.global enter_user32
enter_user32:
    movb $1, compat_live(%rip)
    movl $(USER32_CS), %edx
    jmp .Luser
#endif
.global enter_user
enter_user:
    movl $0x23, %edx
.Luser:
    movw $0x1b, %ax
    movw %ax, %ds
    movw %ax, %es
    movw %ax, %fs
    movw %ax, %gs
    pushq $0x1b
    pushq %rsi                   /* rsp */
    pushq $0x202                 /* user mode is preemptible, IOPL=0 */
    pushq %rdx                   /* CPL 3 code segment */
    pushq %rdi                   /* rip */
    xorl %eax, %eax
    xorl %ebx, %ebx
    xorl %ecx, %ecx
    xorl %edx, %edx              /* no dynamic linker finalizer */
    xorl %edi, %edi
    xorl %esi, %esi
    xorl %ebp, %ebp
    xorl %r8d, %r8d
    xorl %r9d, %r9d
    xorl %r10d, %r10d
    xorl %r11d, %r11d
    xorl %r12d, %r12d
    xorl %r13d, %r13d
    xorl %r14d, %r14d
    xorl %r15d, %r15d
    iretq

/* One kernel stack, non-preemptible in ring 0. Both entries use the same
   full register frame including the five words consumed by iretq. */
.macro save_gprs
    pushq %r15
    pushq %r14
    pushq %r13
    pushq %r12
    pushq %rbp
    pushq %rbx
    pushq %r11
    pushq %rcx
    pushq %r9
    pushq %r8
    pushq %r10
    pushq %rdx
    pushq %rsi
    pushq %rdi
    pushq %rax
.endm

.macro save_user
    save_gprs
#ifdef NATIVE_DESKTOP
    /* The selector may have changed since set_thread_area returned. Drop
       cached 32-bit segment bases before saving a different task's MSRs. */
    cmpb $0, compat_live(%rip)
    je .Lflat\@
    call compat_save
.Lflat\@:
#endif
.endm

.macro restore_gprs
    popq %rax
    popq %rdi
    popq %rsi
    popq %rdx
    popq %r10
    popq %r8
    popq %r9
    popq %rcx
    popq %r11
    popq %rbx
    popq %rbp
    popq %r12
    popq %r13
    popq %r14
    popq %r15
.endm

syscall_entry:
    movq %rsp, user_rsp(%rip)
    leaq stack_top(%rip), %rsp
    pushq $0x1b
    pushq user_rsp(%rip)
    pushq %r11
    pushq $0x23
    pushq %rcx
    save_user
    movq %rsp, %rdi
    call syscall_dispatch
    jmp user_return

#ifdef NATIVE_DESKTOP
/* A DPL-3 interrupt gate switches to long mode on TSS.RSP0 and pushes
   SS, ESP, EFLAGS, CS, EIP in five 64-bit slots. No PIC EOI is needed. */
.global int80_entry
int80_entry:
    cld
    save_user
    movq %rsp, %rdi
    call int80_dispatch
    jmp user_return

compat_no_syscall:
    movl %esp, user_rsp(%rip)
    leaq stack_top(%rip), %rsp
    pushq $0x1b
    movl user_rsp(%rip), %eax
    pushq %rax
    pushq %r11
    pushq $(USER32_CS)
    movl %ecx, %ecx
    pushq %rcx
    movl $-38, %eax
    save_user
    jmp user_return
#endif

.global irq_timer
irq_timer:
    testb $3, 8(%rsp)
    jz irq_wake                  /* interrupt during a kernel idle wait */
    cld
    save_user
    movb $0x20, %al
    outb %al, $0x20
    movq %rsp, %rdi
    call task_tick
    jmp user_return

/* A faulted task is discarded on the dedicated exception stack. */
.global resume_task
resume_task:
    movq %rdi, %rsi
    leaq stack_top-160(%rip), %rsp
    movq %rsp, %rdi
    movl $20, %ecx
    cld
    rep movsq
user_return:
#ifdef NATIVE_DESKTOP
    /* The interrupted SS might refer to a now-cleared TLS descriptor.
       Return through the fixed flat ring-3 stack segment in both ABIs. */
    movq $0x1b, 152(%rsp)
    cmpq $(USER32_CS), 128(%rsp)
    jne .Lsegments_ready
    call compat_restore
    movw $0x1b, %ax
    movw %ax, %ds
    movw %ax, %es
.Lsegments_ready:
#endif
    andq $0x240dd5, 136(%rsp)
    orq $0x202, 136(%rsp)
    restore_gprs
    iretq

/* Only wake the polling loop. A slave IRQ also occupies master IRQ2. */
.global irq_slave_wake, irq_wake
irq_slave_wake:
    pushq %rax
    movb $0x20, %al
    outb %al, $0xa0
    jmp .Leoi_master
irq_wake:
    pushq %rax
    movb $0x20, %al
.Leoi_master:
    outb %al, $0x20
    popq %rax
    iretq

/* Supply an error code for vectors where the CPU does not push one. */
.global cpu_fault
cpu_fault:
.irp n,0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16,17,18,19,20,21,22,23,24,25,26,27,28,29,30,31
exception_\n:
    .if (\n != 8) && (\n < 10 || \n > 14) && (\n != 17) && (\n != 21) && (\n != 29) && (\n != 30)
        pushq $0
    .endif
    pushq $\n
    jmp fault_common
.endr
fault_common:
    cli
    cld
#ifdef NATIVE_DESKTOP
    /* A demand fault must resume the exact interrupted machine state,
       including in a kernel copy to a newly installed user image. */
    save_gprs
    movq %rsp, %rbx
    andq $-16, %rsp
    cmpq $14, 120(%rbx)
    jne .Ltry_signal
    movq %cr2, %rdi
    movq 128(%rbx), %rsi        /* 15 registers, then vector and error */
    call runtime_fault
    testl %eax, %eax
    jnz .Lfault_return
.Ltry_signal:
    cmpq $0x23, 144(%rbx)       /* original CS must be 64-bit user mode */
    jne .Lunhandled
    movq %rbx, %rdi
    movq %cr2, %rsi
    call runtime_trap
    testl %eax, %eax
    jz .Lunhandled
.Lfault_return:
    movq %rbx, %rsp
    restore_gprs
    addq $16, %rsp
    iretq
.Lunhandled:
    leaq 120(%rbx), %rsp
#endif
    movq %rsp, %rdi
    movq %cr2, %rsi
    leaq fault_stack_top(%rip), %rsp
    call arch_fault
    jmp machine_halt

.section .rodata
.balign 8
.global fault_handlers
fault_handlers:
.irp n,0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16,17,18,19,20,21,22,23,24,25,26,27,28,29,30,31
    .quad exception_\n
.endr
mxcsr_default:
    .long 0x1f80

.section .data
.balign 8
gdt:
    .quad 0
    .quad 0x00af9a000000ffff     /* 0x08 kernel code */
    .quad 0x00cf92000000ffff     /* 0x10 kernel data */
    .quad 0x00cff2000000ffff     /* 0x1b user data */
    .quad 0x00affa000000ffff     /* 0x23 user code */
tss_desc:
    .word 103, 0
    .byte 0, 0x89, 0, 0
    .quad 0
#ifdef NATIVE_DESKTOP
    .if (. - gdt + 3) != USER32_CS
        .error "wrong i386 userspace selector"
    .endif
    .quad 0x00cffa000000ffff     /* 0x3b user code, D=1 L=0, flat 4 GiB */
    .zero (TLS32_FIRST * 8) - (. - gdt)
.global tls32_gdt
tls32_gdt:
    .zero TLS32_COUNT * 8
#endif
gdt_pointer:
    .word gdt_pointer - gdt - 1
    .long gdt

.section .boot_bss,"aw",@nobits
.balign 4096
pml4: .skip 4096
pdpt: .skip 4096
pd:   .skip 8192
#ifdef NATIVE_DESKTOP
      .skip 4096
#endif
tss:  .skip 104
user_rsp: .skip 8
.global bash_bytes
bash_bytes: .skip 4
.global package_bytes
package_bytes: .skip 4
.balign 16
.skip 65536
fault_stack_top:
.skip 131072
stack_top:
.section .note.GNU-stack,"",@progbits
