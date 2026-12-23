#include "user.h"
int app_main(void)
{
    int64_t a = uos_mmap(0, 4096, UOS_READ | UOS_WRITE, UOS_MAP_SHARED | UOS_MAP_ANON, 0, 0);
    int64_t b = uos_mmap(0, 4096, UOS_READ | UOS_WRITE, UOS_MAP_PRIVATE | UOS_MAP_ANON, 0, 0);
    if (a < 0 || b < 0) { return 1; }
    volatile unsigned *shared = (void *)(uintptr_t)a, *private = (void *)(uintptr_t)b;
    *shared = 1;
    *private = 2;
    int64_t pid = uos_fork();
    if (!pid) {
        *shared = 3;
        *private = 4;
        return 0;
    }
    if (pid < 0 || uos_wait((uint64_t)pid) || *shared != 3 || *private != 2) { return 2; }
    if (uos_call2(UOS_SYS_FUTEX_WAIT, (uintptr_t)shared, UOS_FUTEX_PI) ||
        uos_call2(UOS_SYS_FUTEX_WAIT, (uintptr_t)shared, UOS_FUTEX_PI) != UOS_EDEADLK ||
        uos_call2(UOS_SYS_FUTEX_WAKE, (uintptr_t)shared, UOS_FUTEX_PI) ||
        uos_call2(UOS_SYS_FUTEX_WAKE, (uintptr_t)shared, UOS_FUTEX_PI) != UOS_EACCES ||
        uos_futex_wait(shared, 3, 1) != UOS_ERROR) {
        return 3;
    }
    uos_puts("PASS: RV64 shared anonymous fork and private COW.\n");
    return 0;
}
