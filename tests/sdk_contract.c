#include "positioned_io.h"
#include "libc.h"

#define CHECK(value) \
    do { \
        if (!(value)) { \
            printf("SDK contract failed at %d\n", __LINE__); \
            return 1; \
        } \
    } while (0)

static int positioned(bool reopen)
{
    const char *path = "/data/sdk-io";
    char first[4] = {0}, last[8] = {0};
    struct uos_io_vector read[] = {{first, 3}, {NULL, 0}, {last, 7}};
    int64_t fd = uos_open(path, reopen ? UOS_READ : UOS_READ | UOS_WRITE | UOS_CREATE | UOS_TRUNC);
    CHECK(fd > 0);
    if (!reopen) {
        char left[] = "abc", right[] = "def";
        struct uos_io_vector write[] = {{left, 3}, {NULL, 0}, {right, 3}};
        CHECK(uos_pwritev(fd, write, 3, 0) == 6);
        CHECK(uos_preadv(fd, read, 3, 0) == 6);
        CHECK(uos_pwritev(fd, write, 3, UINT64_C(0x100000000)) < 0);
        CHECK(uos_pwritev(fd, write, 3, INT64_MAX - 2) == UOS_ERROR);
        CHECK(uos_preadv(fd, read, UOS_POSITIONED_IOV_MAX + 1, 0) == UOS_ERROR);
        CHECK(uos_preadv(fd, NULL, 0, 0) == 0);
        struct uos_file_info info;
        CHECK(!uos_fstat(fd, &info) && info.offset == 0 && info.bytes == 6);
        char byte = 0;
        CHECK(uos_read(fd, &byte, 1) == 1 && byte == 'a');
        CHECK(uos_preadv(fd, read, 3, UINT64_C(0x100000001)) == 0);
        CHECK(!uos_fstat(fd, &info) && info.offset == 1 && info.bytes == 6);
    } else {
        CHECK(uos_preadv(fd, read, 3, 0) == 6);
    }
    CHECK(!strcmp(first, "abc") && !strcmp(last, "def"));
    CHECK(!uos_close(fd) && !uos_sync());
    puts(reopen ? "PASS: positioned data reopened" : "PASS: positioned vectors");
    return 0;
}

static bool await_child_state(uint64_t child, unsigned expected)
{
    int64_t deadline = uos_time_ms() + 500;
    do {
        struct uos_child_info state;
        if (uos_child_poll(child, &state)) { return false; }
        if (state.state == expected) { return true; }
        if (state.finished) { return false; }
        (void)uos_yield();
    } while (uos_time_ms() < deadline);
    return false;
}

static int lock_test(void)
{
    const char *path = "/data/sdk-lock";
    CHECK(uos_replace(path, "lock", 4) == 4);
    int64_t fd = uos_nfd_open(path, UOS_READ);
    CHECK(fd >= 3);
    struct uos_file_lock lock = {.first = 1, .length = 2, .mode = UOS_LOCK_SHARED};
    CHECK(!uos_nfd_lock((unsigned)fd, &lock));
    int64_t child = uos_fork();
    CHECK(child >= 0);
    if (!child) {
        CHECK(!uos_nfd_lock((unsigned)fd, &lock));
        lock.mode = UOS_LOCK_EXCLUSIVE;
        CHECK(uos_nfd_lock((unsigned)fd, &lock) == UOS_EAGAIN);
        struct uos_file_lock adjacent = {.first = 3, .length = 1, .mode = UOS_LOCK_EXCLUSIVE};
        CHECK(!uos_nfd_lock((unsigned)fd, &adjacent));
        CHECK(!uos_nfd_close((unsigned)fd));
        return 0;
    }
    CHECK(!uos_wait((uint64_t)child));
    struct uos_file_lock adjacent = {.first = 3, .length = 1, .mode = UOS_LOCK_EXCLUSIVE};
    CHECK(!uos_nfd_lock((unsigned)fd, &adjacent));
    lock.mode = UOS_LOCK_EXCLUSIVE;
    CHECK(!uos_nfd_lock((unsigned)fd, &lock));
    child = uos_fork();
    CHECK(child >= 0);
    if (!child) {
        lock.timeout_ms = 2000;
        CHECK(uos_nfd_lock((unsigned)fd, &lock) == UOS_EINTR);
        return 0;
    }
    CHECK(
        await_child_state((uint64_t)child, UOS_PROCESS_FILE_LOCK_WAIT) &&
        !uos_signal_send((uint64_t)child, UOS_SIGUSR1) && !uos_wait((uint64_t)child));
    child = uos_fork();
    CHECK(child >= 0);
    if (!child) {
        lock.timeout_ms = 2000;
        CHECK(!uos_nfd_lock((unsigned)fd, &lock));
        return 0;
    }
    CHECK(await_child_state((uint64_t)child, UOS_PROCESS_FILE_LOCK_WAIT));
    CHECK(!uos_nfd_close((unsigned)fd));
    CHECK(await_child_state((uint64_t)child, UOS_PROCESS_EXITED) && !uos_wait((uint64_t)child));
    fd = uos_nfd_open(path, UOS_READ);
    struct uos_file_info finfo = {0};
    CHECK(
        fd >= 3 && !uos_nfd_fstat((unsigned)fd, &finfo) && finfo.bytes == 4 &&
        uos_nfd_fstat(UOS_NUMBERED_FD_MAX, &finfo) == UOS_EBADF && !uos_nfd_lock((unsigned)fd, &lock) &&
        !uos_nfd_close((unsigned)fd));
    puts("PASS: numbered file locks");
    return 0;
}

int app_main(void)
{
    char mode[16];
    CHECK(uos_arg(1, mode, sizeof(mode)) > 0);
    if (!strcmp(mode, "caps")) {
        struct sdk_abi_info info;
        char small[1] = {'!'};
        CHECK(uos_call4(UOS_SYS_SYSTEM_STATS, (uintptr_t)small, sizeof(small), UOS_STATS_ABI_CAPS, 0) == UOS_ENOSPC);
        CHECK(small[0] == '!' && uos_abi_query(&info));
        CHECK(
            info.sdk_version == OUROS_SDK_VERSION && info.syscall_abi == OUROS_SYSCALL_ABI_VERSION &&
            info.syscall_abi_minor == OUROS_SYSCALL_ABI_MINOR && info.arch == package_host_arch());
        CHECK(sdk_abi_has(&info, "native") && sdk_abi_has(&info, "posix_core") && sdk_abi_has(&info, "v7"));
        CHECK(sdk_abi_has(&info, "gui") == (info.arch == PACKAGE_ARCH_AARCH64));
        printf(
            "PASS: live ABI %u.%u arch=%s features=%s\n", info.syscall_abi, info.syscall_abi_minor,
            package_arch_name(info.arch), info.features);
        return 0;
    }
    if (!strcmp(mode, "locks")) { return lock_test(); }
    return positioned(!strcmp(mode, "reopen"));
}
