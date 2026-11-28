OUTPUT_FORMAT("elf64-littleaarch64")
OUTPUT_ARCH(aarch64)
ENTRY(_start)

PHDRS
{
    rx PT_LOAD FILEHDR PHDRS FLAGS(5);
    ro PT_LOAD FLAGS(4);
    rw PT_LOAD FLAGS(6);
}

SECTIONS
{
    . = 0x2000000000 + SIZEOF_HEADERS;
    .text : ALIGN(16) { KEEP(*(.text.start)) *(.text .text.*) } :rx

    .rodata ALIGN(4096) : { *(.rodata .rodata.*) } :ro
    .data ALIGN(4096) : { *(.data .data.*) } :rw
    .bss (NOLOAD) : ALIGN(16) { *(.bss .bss.* COMMON) } :rw

    ASSERT(SIZEOF(.rodata) > 0 && SIZEOF(.data) > 0, "segmented applications need read-only and initialized writable data")
    ASSERT(. - 0x2000000000 <= 32768, "segmented application exceeds the eight-page ELF image arena")
    /DISCARD/ : { *(.comment .note.* .eh_frame* .ARM.exidx* .ARM.extab*) }
}
