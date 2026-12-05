.text
.global _start
.extern main
_start:
 bl main
 mov x8, #0
 svc #0
