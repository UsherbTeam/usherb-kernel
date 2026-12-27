/* SPDX-License-Identifier: GPL-2.0-only */
ENTRY(tools_start)
SECTIONS {
    . = 0xb600000;
    .text : { KEEP(*(.entry)) *(.text .text.*) }
    .rodata : { *(.rodata .rodata.*) }
    .data : { *(.data .data.*) }
    .bss : { *(.bss .bss.* COMMON) }
    ASSERT(. <= 0xb610000, "utility image exceeds reserved space")
    /DISCARD/ : { *(.comment .note* .eh_frame*) }
}
