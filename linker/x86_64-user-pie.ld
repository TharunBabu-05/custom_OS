OUTPUT_ARCH(i386:x86-64)
ENTRY(_start)
PHDRS {
    rx PT_LOAD FILEHDR PHDRS FLAGS(5);
    ro PT_LOAD FLAGS(4);
    rw PT_LOAD FLAGS(6);
    dynamic PT_DYNAMIC FLAGS(6);
}
SECTIONS {
    . = SIZEOF_HEADERS;
    .text : ALIGN(16) { *(.text.start .text .text.*) } :rx
    . = ALIGN(4096);
    .rodata : { *(.rodata .rodata.* .srodata .srodata.*) } :ro
    .note.ouros.sdk ALIGN(4) : { KEEP(*(.note.ouros.sdk)) } :ro
    .dynsym : { *(.dynsym) } :ro
    .dynstr : { *(.dynstr) } :ro
    .hash : { *(.hash) } :ro
    .gnu.hash : { *(.gnu.hash) } :ro
    .rela.dyn : { *(.rela.dyn) } :ro
    .rela.plt : { *(.rela.plt) } :ro
    .dynamic ALIGN(4096) : { *(.dynamic) } :rw :dynamic
    .got : { *(.got .got.*) } :rw
    .data : { *(.data .data.* .sdata .sdata.*) } :rw
    .bss (NOLOAD) : { *(.bss .bss.* .sbss .sbss.* COMMON) } :rw
    /DISCARD/ : { *(.comment .eh_frame .riscv.attributes) }
    ASSERT(. <= 0xc0000, "x86_64 PIE exceeds its mapped image region")
}
