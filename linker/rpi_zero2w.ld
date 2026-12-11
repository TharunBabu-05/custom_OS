ENTRY(_start)
PHDRS { code PT_LOAD FLAGS(5); data PT_LOAD FLAGS(6); }
SECTIONS
{
    . = 0x80000;
    __kernel_start = .;
    __boot_dtb_start = __kernel_start - 0x80000 + 0x02000000;
    __text_start = .;
    .text : {
        KEEP(*(.text.boot))
        *(.text.cpu_lifecycle)
        *(.text .text.*)
        . = ALIGN(4096);
    } :code
    __text_end = .;
    .rodata : {
        KEEP(*(.rodata.pi5_console))
        *(.rodata .rodata.*)
        . = ALIGN(4096);
    } :code
    __rodata_end = .;
    . = ALIGN(4096);
    .data : {
        __data_start = .;
        *(.data .data.*)
        *(.got .got.*)
        __data_end = .;
    } :data
    __image_file_end = .;
    .bss (NOLOAD) : {
        . = ALIGN(8); __bss_start = .;
        . = ALIGN(4096); __cpu_bss_start = .;
        *(.bss.cpu_only)
        . = ALIGN(4096); __cpu_bss_end = .;
        *(SORT_BY_ALIGNMENT(.bss*)) *(COMMON)
        . = ALIGN(8); __bss_end = .;
    } :data
    .crash_retained (NOLOAD) : { *(.crash_retained) } :data
    .stack_guard (NOLOAD) : {
        . = ALIGN(4096); __stack_guard = .; . += 4096;
    } :data
    .stack (NOLOAD) : {
        . = ALIGN(4096); __stack_bottom = .;
        . += 0x10000; __stack_top = .;
    } :data
    __kernel_end = .;
    /DISCARD/ : { *(.comment) *(.note*) *(.eh_frame*) }
    ASSERT(__kernel_end <= __boot_dtb_start, "Image overlaps reserved DTB region")
}
