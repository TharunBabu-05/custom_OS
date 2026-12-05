ENTRY(efi_main)
PHDRS { code PT_LOAD FLAGS(5); data PT_LOAD FLAGS(6); }
SECTIONS {
    . = 0x1000;
    .text : {
        efi_payload_start = .;
        KEEP(*(.text.entry))
        *(.text .text.*) *(.rodata .rodata.*)
    } :code
    .data ALIGN(4096) : {
        efi_data_start = .;
        *(.data .data.*)
        *(.bss .bss.*) *(COMMON)
        BYTE(0)
        efi_payload_end = .;
    } :data
    /DISCARD/ : { *(.comment .eh_frame .gnu*) }
}
