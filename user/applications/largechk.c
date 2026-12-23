#include "user.h"

static volatile unsigned char initialized[2 * 1024 * 1024 + 1] = {0x2a, [1024 * 1024] = 0x37, [2 * 1024 * 1024] = 0xa5};
static volatile unsigned char zeroed[1024 * 1024 + 1];

int app_main(void)
{
    if (initialized[0] != 0x2a || initialized[1024 * 1024] != 0x37 || initialized[2 * 1024 * 1024] != 0xa5 ||
        zeroed[0] || zeroed[1024 * 1024]) {
        return 1;
    }
    zeroed[1024 * 1024] = 0x79;
    int64_t child = uos_fork();
    if (child < 0) { return 2; }
    if (!child) {
        initialized[0] = 0x13;
        zeroed[1024 * 1024] = 0x82;
        return initialized[0] != 0x13 || zeroed[1024 * 1024] != 0x82;
    }
    if (uos_wait((uint64_t)child) || initialized[0] != 0x2a || zeroed[1024 * 1024] != 0x79) { return 3; }
    uos_puts("PASS: multi-megabyte ELF data, demand-zero BSS and private fork writes.\n");
    return 0;
}
