ENTRY(x86_boot)
SECTIONS
{
    . = 0x100000;
    .boot : { KEEP(*(.boot.headers)) *(.boot.text) }
    .text : { *(.text .text.*) }
    .rodata : { *(.rodata .rodata.*) }
    .data : { *(.data .data.*) }
    x86_file_end = .;
    .bss (NOLOAD) : ALIGN(4096) { *(.bss .bss.*) *(COMMON) }
    x86_memory_end = .;
    /DISCARD/ : { *(.eh_frame*) *(.comment) *(.note*) }
}
