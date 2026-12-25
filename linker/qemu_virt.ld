ENTRY(_start)
PHDRS
{
    code PT_LOAD FLAGS(5);
    data PT_LOAD FLAGS(6);
}
SECTIONS
{
    /* Leave 2 MiB at RAM start for the QEMU-provided DTB. */
    . = 0x40200000;
    __kernel_start = .;
    __text_start = .;
    .text : { KEEP(*(.text.boot)) *(.text .text.*) . = ALIGN(4096); } :code
    __text_end = .;
    .rodata : {
        *(.rodata .rodata.*)
        /* -DebugMemory constructors: the sanitizer registers globals (task
         * 565). Other builds have none, and nothing moves. */
        __init_array_start = ALIGN(8);
        KEEP(*(SORT(.init_array.*))) KEEP(*(.init_array))
        __init_array_end = .;
        . = ALIGN(4096);
    } :code
    __rodata_end = .;
    /* Read-only after init (task 564): sealed when boot finishes. Empty in
     * builds that do not use it, and then nothing moves. */
    . = ALIGN(4096);
    .data.ro_after_init : {
        __ro_after_init_start = .;
        *(.data..ro_after_init)
        . = ALIGN(4096);
        __ro_after_init_end = .;
    } :data
    . = ALIGN(4096);
    .data : {
        __data_start = .;
        *(.data .data.*)
        *(.got .got.*)
        __data_end = .;
    } :data
    .bss (NOLOAD) : {
        . = ALIGN(8);
        __bss_start = .;
        . = ALIGN(4096); __cpu_bss_start = .;
        *(.bss.cpu_only)
        . = ALIGN(4096); __cpu_bss_end = .;
        *(.bss .bss.*) *(COMMON)
        . = ALIGN(8);
        __bss_end = .;
    } :data
    .crash_retained (NOLOAD) : { *(.crash_retained) } :data
    .stack_guard (NOLOAD) : {
        . = ALIGN(4096); __stack_guard = .; . += 4096;
    } :data
    .stack (NOLOAD) : {
        . = ALIGN(4096);
        __stack_bottom = .;
        . += 0x10000;
        __stack_top = .;
    } :data
    __kernel_end = .;
    /DISCARD/ : { *(.comment) *(.note*) *(.eh_frame*) *(.fini_array*) }
    ASSERT(__kernel_end < 0x41000000, "Early image exceeds its 16 MiB RAM contract")
}
