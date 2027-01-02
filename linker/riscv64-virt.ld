OUTPUT_ARCH(riscv)
ENTRY(_start)
PHDRS { text PT_LOAD FLAGS(5); data PT_LOAD FLAGS(6); }
SECTIONS {
    . = 0x80200000;
    .text : { *(.text.boot) *(.text .text.*) *(.rodata .rodata.*) } :text
    .user ALIGN(4096) : {
        __user_start = .;
        KEEP(*(.user.text .user.rodata))
        __user_end = .;
    } :text
    ASSERT(SIZEOF(.user) <= 4096, "RV64 user fixture exceeds one page")
    . = ALIGN(4096);
    __text_end = .;
    .data : { PROVIDE(__global_pointer$ = . + 0x800); *(.data .data.* .sdata .sdata.*) } :data
    .bss (NOLOAD) : {
        __bss_start = .;
        *(.bss .bss.* .sbss .sbss.* COMMON)
        . = ALIGN(8);
        __bss_end = .;
    } :data
    /DISCARD/ : { *(.comment .eh_frame .riscv.attributes) }
    PROVIDE(__rv_arena_base = 0x80600000);
    ASSERT(. <= __rv_arena_base, "RV64 kernel overlaps the allocator arena")
}
