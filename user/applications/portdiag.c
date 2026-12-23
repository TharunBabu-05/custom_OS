#include "user.h"
#include "uos_mutex.h"

static int failed(const char *stage)
{
    uos_puts("FAIL: portdiag ");
    uos_puts(stage);
    uos_puts("\n");
    return 1;
}

static int fault_test(void)
{
    int64_t pid = uos_fork();
    if (pid < 0) { return failed("fork for core"); }
    if (!pid) {
        uintptr_t address = 0x10000;
        __asm__ volatile("" : "+r"(address));
        return *(volatile unsigned char *)address;
    }
    struct uos_child_core core;
    if (uos_child_core(0, &core) != UOS_ECHILD) { return failed("core ownership"); }
    int64_t rc;
    do {
        rc = uos_child_core((uint64_t)pid, &core);
        if (rc == UOS_EAGAIN) { (void)uos_yield(); }
    } while (rc == UOS_EAGAIN);
#if defined(__aarch64__)
    const unsigned machine = UOS_CORE_AARCH64, registers = 31;
#elif defined(__riscv)
    const unsigned machine = UOS_CORE_RISCV64, registers = 32;
#else
    const unsigned machine = UOS_CORE_X86_64, registers = 15;
#endif
    if (rc || core.version != UOS_CORE_VERSION || core.architecture != machine || core.register_count != registers ||
        core.fault.pid != (uint64_t)pid || core.fault.reason != UOS_STOP_FAULT || core.fault.code != 125 ||
        !(core.fault.flags & UOS_FAULT_FAR_VALID) || core.fault.far != 0x10000 || !core.fault.pc ||
        !core.stack_pointer) {
        return failed("core fields");
    }
    static const char hex[] = "0123456789abcdef";
    char digest[65];
    for (unsigned i = 0; i < 32; ++i) {
        digest[2 * i] = hex[core.image_sha256[i] >> 4];
        digest[2 * i + 1] = hex[core.image_sha256[i] & 15];
    }
    digest[64] = 0;
    uos_puts("Core image SHA256 ");
    uos_puts(digest);
    uos_puts("\n");
    char pc[19] = "0x";
    for (unsigned i = 0; i < 16; ++i) { pc[2 + i] = hex[(core.fault.pc >> (60 - 4 * i)) & 15]; }
    pc[18] = 0;
    uos_puts("Core fault PC ");
    uos_puts(pc);
    uos_puts("\n");
    if (uos_wait((uint64_t)pid) != 125 || uos_child_core((uint64_t)pid, &core) != UOS_ECHILD) {
        return failed("core reap");
    }
    return 0;
}

static int mapping_test(void)
{
    int64_t fd = uos_open("/boot/HELLO.ELF", UOS_READ);
    if (fd < 0) { return failed("open mapping source"); }
    int64_t mapping = uos_mmap(0, 4, UOS_READ, UOS_MAP_PRIVATE, (uint64_t)fd, 0);
    if (mapping <= 0 || uos_close((uint64_t)fd)) { return failed("map and close source"); }
    const unsigned char *file = (void *)(uintptr_t)mapping;
    if (file[0] != 0x7f || file[1] != 'E' || file[2] != 'L' || file[3] != 'F' || uos_msync((void *)file, 4096) ||
        uos_munmap((void *)file, 4096)) {
        return failed("map contents and sync");
    }
#if defined(__aarch64__)
    const unsigned fork_map = UOS_MAP_PRIVATE, parent_value = 17;
#else
    const unsigned fork_map = UOS_MAP_SHARED, parent_value = 42;
#endif
    mapping = uos_mmap(0, 4096, UOS_READ | UOS_WRITE, fork_map | UOS_MAP_ANON, 0, 0);
    if (mapping <= 0) { return failed("anonymous map"); }
    volatile uint32_t *word = (void *)(uintptr_t)mapping;
    struct uos_pi_mutex *mutex = (void *)(uintptr_t)(mapping + 64);
    if (uos_pi_mutex_lock(mutex, 100) || uos_pi_mutex_unlock(mutex)) { return failed("PI futex"); }
    *word = 17;
    int64_t pid = uos_fork();
    if (pid < 0) { return failed("fork for shared map"); }
    if (!pid) {
        if (*word != 17) { return 1; }
        *word = 42;
        return 0;
    }
    if (uos_wait((uint64_t)pid) || *word != parent_value || uos_munmap((void *)word, 4096)) {
        return failed("fork visibility and cleanup");
    }
    return 0;
}

static int limit_test(void)
{
    if (uos_alloc_pages(16) != UOS_ENOMEM) { return 11; }
    int64_t page = uos_alloc_pages(1);
    if (page < 0) { return 12; }
    if (uos_free_pages((void *)(uintptr_t)page)) { return 13; }
    int64_t legacy = uos_open("/boot/HELLO.ELF", UOS_READ);
    int64_t numbered = uos_nfd_open("/boot/HELLO.ELF", UOS_READ);
    if (legacy < 0 || numbered < 0 || uos_open("/boot/HELLO.ELF", UOS_READ) != UOS_ENOSPC ||
        uos_nfd_open("/boot/HELLO.ELF", UOS_READ) != UOS_ENOSPC || uos_fork() != UOS_EACCES) {
        return 14;
    }
    if (uos_close((uint64_t)legacy) || uos_nfd_close((unsigned)numbered)) {
        return failed("service descriptor release");
    }
    int64_t reopened = uos_nfd_open("/boot/HELLO.ELF", UOS_READ);
    return reopened < 0 || uos_nfd_close((unsigned)reopened) ? failed("service descriptor reuse") : 0;
}

int app_main(void)
{
    if (uos_argc() == 2) { return limit_test(); }
    if (fault_test() || mapping_test()) { return 1; }
    uos_puts("PASS: portable register core, private file mapping and fork visibility.\n");
    return 0;
}
