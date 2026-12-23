#include "user.h"
int app_main(void)
{
    char byte;
    if (uos_write((const void *)(uintptr_t)0x80000, 1) != UOS_EFAULT ||
        uos_write((const void *)(uintptr_t)0, 1) != UOS_EFAULT ||
        uos_write((const void *)(uintptr_t)UINT64_C(0x0000800000000000), 1) != UOS_EFAULT ||
        uos_write((const void *)(uintptr_t)UINT64_MAX, 8) != UOS_EFAULT) {
        return 1;
    }
    int64_t page = uos_alloc_pages(1);
    if (page < 0) { return 2; }
    if (uos_write((const void *)(uintptr_t)(page + 4095), 2) != UOS_EFAULT || uos_free_pages((void *)(uintptr_t)page)) {
        return 2;
    }
    int64_t file = uos_open("/boot/HELLO.ELF", UOS_READ);
    if (file < 0) { return 2; }
    if (uos_read((uint64_t)file, (void *)(uintptr_t)0x80000, 1) != UOS_EFAULT ||
        uos_read((uint64_t)file, (void *)(uintptr_t)app_main, 1) != UOS_EFAULT ||
        uos_read((uint64_t)file, (void *)(uintptr_t)UINT64_MAX, 8) != UOS_EFAULT ||
        uos_read((uint64_t)file, &byte, 1) != 1 || byte != 0x7f || uos_close((uint64_t)file) != 0) {
        return 3;
    }
    (void)uos_puts("PASS: EL0 syscall pointers rejected kernel/null/overflow ranges; valid cursor unchanged.\n");
    return 0;
}
