/* SPDX-License-Identifier: GPL-2.0-only */
OUTPUT_FORMAT(elf64-x86-64)
ENTRY(_start)
PHDRS {
    code PT_LOAD FLAGS(5);
    data PT_LOAD FLAGS(6);
}
SECTIONS {
    . = 0x100000;
    .multiboot : { KEEP(*(.multiboot)) } :code
    .text : { *(.boot) *(.text .text.*) } :code
    .rodata : { *(.rodata .rodata.*) } :code
    . = ALIGN(4096);
    .data : { *(.data .data.*) } :data
    .boot_bss ALIGN(4096) (NOLOAD) : {
        bss_start = .;
        *(.boot_bss)
        . = ALIGN(16);
        boot_bss_end = .;
    } :data

    /* Keep GRUB's LOAD segments low. boot.S clears the remaining globals
       after moving modules, either in place or in the native metadata area. */
    .bss (DEFINED(native_desktop) ? 0x1f400000 : ALIGN(4096)) (NOLOAD) : {
        *(.bss .bss.* COMMON)
        . = ALIGN(16);
        globals_end = .;
    } :NONE
    bss_end = DEFINED(native_desktop) ? boot_bss_end : globals_end;
    ASSERT(bss_end <= (DEFINED(native_desktop) ? 0x200000 : 0x400000),
           "Kernel overlaps userspace")
    ASSERT(globals_end <= 0x1f800000, "Kernel globals overlap scheduler")
    /DISCARD/ : { *(.comment .note* .eh_frame*) }
}
