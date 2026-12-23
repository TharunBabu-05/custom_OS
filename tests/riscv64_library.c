#include "libc.h"
#include "user.h"

int app_main(void)
{
    char *local = getenv("PATH");
    if (!local || strcmp(local, "/boot")) { return 1; }
    if (uos_argc() > 1) {
        *(volatile unsigned char *)(uintptr_t)&strcmp = 0;
        return 2;
    }
    char block[512];
#ifdef RVLIB_a
    *local = 'a';
    memset(block, 'a', sizeof(block));
    for (unsigned i = 0; i < 12; ++i) {
        if (uos_write(block, sizeof(block)) != sizeof(block) || *local != 'a') { return 3; }
    }
#else
    *local = 'b';
    unsigned bytes = 0;
    for (;;) {
        int64_t count = uos_stdin(block, sizeof(block));
        if (count < 0 || *local != 'b') { return 4; }
        if (!count) { break; }
        for (int64_t i = 0; i < count; ++i) {
            if (block[i] != 'a') { return 5; }
        }
        bytes += (unsigned)count;
    }
    if (bytes != 12 * sizeof(block)) { return 6; }
    uos_puts("PASS: RV64 shared library calls and private globals.\n");
#endif
    return 0;
}
