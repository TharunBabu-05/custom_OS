#include "../../include/sdk_version.h"

/* Link into a read-only LOAD range, including in sectionless executables. */
.pushsection .note.ouros.sdk,"a",%note
.balign 4
.long 6, 12, 0x4f555301
.asciz "OurOS"
.balign 4
.long 1, OUROS_SDK_VERSION, OUROS_SYSCALL_ABI_VERSION
.popsection
