/* SPDX-License-Identifier: MPL-2.0 */
ENTRY(__start)

SECTIONS
{
    .text : {
        KEEP(*(.text.entry))
        *(.text .text.* .rodata .rodata.* .data.rel.ro .data.rel.ro.*)
    }
    .data : { *(.data .data.*) }
    .bss : { *(.bss .bss.* COMMON) }
}

ASSERT(__start == ADDR(.text), "AmigaDOS must enter NvidiaInfo at the start of its code hunk")
