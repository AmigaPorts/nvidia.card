/* SPDX-License-Identifier: MPL-2.0 */
/* Adapted from AmigaPorts/virtiogfx.card d7c413097e5f402866437ee1891c565dbf0d617d
 * src/os4/module.lds (MPL-2.0). See LICENSE. */
SECTIONS
{
    .text : { *(.text*) }
    .rodata : { *(.rodata*) *(.sdata2*) }
    .data : { *(.data*) *(.sdata*) }
    .bss : { *(.bss*) *(.sbss*) }
}
