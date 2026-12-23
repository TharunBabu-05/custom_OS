#include "user.h"
int app_main(void)
{
#if defined(__x86_64__)
    if (uos_write((const void *)(uintptr_t)0x100000, 1) != UOS_EFAULT) { return 2; }
#endif
    static const char hello[] = "Hello from an OurOS EL0 application.\n";
    return uos_write(hello, sizeof(hello) - 1) == (int64_t)(sizeof(hello) - 1) ? 0 : 1;
}
