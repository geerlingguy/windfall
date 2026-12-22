/* SPDX-License-Identifier: MIT */
/* What the kernel needs comes first, in one piece from address 0; the tables that only windfall-image reads follow.
 * No writable data: the slot is in the kernel's read-only text. */
PHDRS { load PT_LOAD FLAGS(5); tables PT_LOAD FLAGS(4); dyn PT_DYNAMIC FLAGS(4); }
SECTIONS {
    . = 0;
    .text : ALIGN(16) { *(.text*) } :load
    .rodata : ALIGN(16) { *(.rodata*) *(.data.rel.ro*) } :load
    .got : ALIGN(8) { *(.got*) } :load
    . = ALIGN(4096);
    .dynsym : { *(.dynsym) } :tables
    .dynstr : { *(.dynstr) } :tables
    .hash : { *(.hash) } :tables
    .rela.dyn : { *(.rela*) } :tables
    .dynamic : { *(.dynamic) } :tables :dyn
    .data : { *(.data*) *(.bss*) *(COMMON) } :tables
    ASSERT(SIZEOF(.data) == 0, "the module may not have writable data")
    /DISCARD/ : { *(.comment) *(.note*) *(.eh_frame*) }
}
