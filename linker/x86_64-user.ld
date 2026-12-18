ENTRY(_start)
PHDRS { user PT_LOAD FLAGS(5); data PT_LOAD FLAGS(6); }
SECTIONS
{
    . = 0x100000000;
    .text : { *(.text.start) *(.text .text.* .ltext .ltext.*) *(.rodata .rodata.* .lrodata .lrodata.*) } :user
    .note.ouros.sdk ALIGN(4) : { KEEP(*(.note.ouros.sdk)) } :user
    .data ALIGN(4096) : { *(.data .data.* .ldata .ldata.*) } :data
    .bss ALIGN(4096) (NOLOAD) : { *(.bss .bss.* .lbss .lbss.*) *(COMMON) } :data
    /DISCARD/ : { *(.eh_frame*) *(.comment) *(.note*) }
}
