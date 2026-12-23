#include "user.h"

int app_main(void)
{
    struct uos_credentials identity;
    if (uos_call2(UOS_SYS_CREDENTIALS, UOS_CREDENTIAL_INFO, (uintptr_t)&identity) || identity.uid != 1001 ||
        identity.gid != 1002 || identity.capabilities != UOS_ALLOW_FILE_WRITE) {
        return 1;
    }
    int64_t file = uos_open("/data/app-config.ini", UOS_READ);
    char first;
    if (file < 0 || uos_read((uint64_t)file, &first, 1) != 1 || first != ';' || uos_close((uint64_t)file)) { return 2; }
    int64_t heap = uos_alloc_pages(16);
    uint64_t token = 0;
    if (heap < 0 || uos_call4(UOS_SYS_VM_CREATE, 0, 32, 0, (uintptr_t)&token) != UOS_ENOMEM ||
        uos_free_pages((void *)(uintptr_t)heap)) {
        return 3;
    }
    if (uos_replace("/tmp/sdk-health", "healthy", 7) != 7) { return 5; }
    for (;;) {
        if (uos_sleep_ms(1000)) { return 4; }
    }
}
