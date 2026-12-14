OUTPUT_FORMAT("elf64-littleaarch64")
OUTPUT_ARCH(aarch64)
ENTRY(_start)
PHDRS
{
    rx PT_LOAD FILEHDR PHDRS FLAGS(5);
    ro PT_LOAD FLAGS(4);
    rw PT_LOAD FLAGS(6);
    dynamic PT_DYNAMIC FLAGS(6);
}
SECTIONS
{
    . = SIZEOF_HEADERS;
    .text : ALIGN(16) { KEEP(*(.text.start)) *(.text .text.*) *(.plt .plt.*) } :rx
    . = ALIGN(4096);
    .rodata : { *(.rodata .rodata.*) } :ro
    .note.ouros.sdk ALIGN(4) : { KEEP(*(.note.ouros.sdk)) } :ro
    .hash : { *(.hash) } :ro
    .gnu.hash : { *(.gnu.hash) } :ro
    .dynsym : { *(.dynsym) } :ro
    .dynstr : { *(.dynstr) } :ro
    .rela.dyn : { *(.rela.dyn) } :ro
    .rela.plt : { *(.rela.plt) } :ro
    . = ALIGN(4096);
    .dynamic : { *(.dynamic) } :rw :dynamic
    .got : { *(.got .got.*) } :rw
    .data : ALIGN(16) { *(.data .data.*) } :rw
    .bss (NOLOAD) : ALIGN(16) { *(.bss .bss.* COMMON) } :rw
    /DISCARD/ : { *(.comment .note.* .eh_frame* .ARM.exidx* .ARM.extab*) }
}
