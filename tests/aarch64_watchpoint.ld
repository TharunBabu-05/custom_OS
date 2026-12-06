OUTPUT_ARCH(aarch64)
ENTRY(_start)
PHDRS { text PT_LOAD FILEHDR PHDRS FLAGS(5); data PT_LOAD FLAGS(6); }
SECTIONS {
  . = 0x2000000000 + SIZEOF_HEADERS;
  .text : { *(.text) } :text
  . = 0x2000002000;
  .data : { *(.data) } :data
}
