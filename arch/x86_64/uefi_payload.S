.section .rdata,"dr"
.global x86_payload,x86_payload_end,x86_payload_address
.balign 16
x86_payload:
    .incbin "build/x86_64-virt/OurOS-QEMU-x86_64.img"
x86_payload_end:
.balign 8
x86_payload_address:
    .quad x86_payload
