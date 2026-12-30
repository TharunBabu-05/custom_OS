#include "user.h"
int app_main(void)
{
    if (uos_argc() == 2) {
        char affinity[4];
        int64_t bytes = uos_arg(1, affinity, sizeof(affinity));
        unsigned mask = 0;
        if (bytes <= 0 || bytes >= (int64_t)sizeof(affinity)) { return 2; }
        for (int64_t i = 0; i < bytes; ++i) {
            if (affinity[i] < '0' || affinity[i] > '9') { return 2; }
            mask = mask * 10 + (unsigned)(affinity[i] - '0');
        }
        if (!mask || mask > 255 || uos_sched_control(UOS_SCHED_AFFINITY, 0, mask)) { return 2; }
    }
    (void)uos_puts("EL0 timeout test: infinite user loop.\n");
    for (;;) { __asm__ volatile("nop"); }
}
