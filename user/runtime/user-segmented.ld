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
    image_base = DEFINED(__app_base) ? __app_base : 0x2000000000;
    . = image_base + SIZEOF_HEADERS;
    .text : ALIGN(16) { KEEP(*(.text.start)) *(.text .text.*) } :rx

    .rodata ALIGN(4096) : { *(.rodata .rodata.*) } :ro
    .note.ouros.sdk ALIGN(4) : { KEEP(*(.note.ouros.sdk)) } :ro
    . = ALIGN(4096);
    .data : { *(.data .data.*) } :rw
    .bss (NOLOAD) : ALIGN(16) { *(.bss .bss.* COMMON) } :rw

    ASSERT(. - image_base <= 0x1000000, "segmented application exceeds the ELF image arena")
    /DISCARD/ : { *(.comment .note.* .eh_frame* .ARM.exidx* .ARM.extab*) }
}
