#include "user.h"
#include "libc.h"

int app_main(void)
{
    char sample[32], number[] = "29", *end = NULL;
    if (strtol(number, &end, 10) != 29 || end != number + 2 || snprintf(sample, sizeof(sample), "shared %d", 42) != 9) {
        return 1;
    }
    for (unsigned i = 0; i < 10; ++i) {
        if (sample[i] != "shared 42"[i]) { return 2; }
    }
    if (uos_argc() > 1) {
        char mode[16];
        if (uos_arg(1, mode, sizeof(mode)) > 0 && !strcmp(mode, "trace")) { return malloc(19) ? 0 : 5; }
        for (unsigned i = 0; i < 10; ++i) {
            if (uos_sleep_ms(1000)) { return 4; }
        }
    } else if (fprintf(stdout, "PASS: dynamic interpreter, libc symbols and PLT calls.\n") <= 0) {
        return 3;
    }
    return 0;
}
