/* SPDX-License-Identifier: GPL-2.0-only */
OUTPUT_FORMAT(elf64-x86-64)
ENTRY(_start)
PHDRS {
    code PT_LOAD FLAGS(5);
    data PT_LOAD FLAGS(6);
}
SECTIONS {
    . = 0x7c00;
    .boot : { KEEP(*(.boot)) } :code
    .text : { *(.text .text.*) } :code
    .rodata : { *(.rodata .rodata.*) } :code
    .data : { *(.data .data.*) } :data
    ASSERT(. <= 0xfc00, "Kernel exceeds 32 KiB El Torito preload")
    .bss (NOLOAD) : {
        bss_start = .;
        *(.bss .bss.* COMMON)
        bss_end = .;
    } :data
    ASSERT(. <= 0x60000, "BSS leaves less than 128 KiB for stack")
    /DISCARD/ : { *(.comment .note* .eh_frame*) }
}
