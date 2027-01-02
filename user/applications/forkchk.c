#include "user.h"
#if (defined(__riscv) && __riscv_xlen == 64) || defined(__x86_64__)
#include "libc.h"
static volatile unsigned initialized = 17;
static volatile unsigned zeroed;
#if defined(__x86_64__)
static int x86_waitpid_cancel(void)
{
    int64_t child = uos_clone_namespace(UOS_CLONE_NEWPID, NULL);
    if (child < 0) { return 21; }
    if (!child) {
        int64_t descendant = uos_fork();
        if (descendant < 0) { exit(1); }
        if (!descendant) {
            for (;;) { (void)uos_yield(); }
        }
        (void)uos_call4(UOS_SYS_WAITPID, (uint64_t)descendant, 0, 0, 0);
        exit(2);
    }
    struct uos_child_info info;
    int64_t until = uos_time_ms() + 3000;
    do {
        if (uos_time_ms() >= until || uos_child_poll((uint64_t)child, &info) || info.finished) { return 21; }
        (void)uos_yield();
    } while (info.state != UOS_PROCESS_WAIT_CHILD);
    int status = -1;
    if (uos_child_cancel((uint64_t)child) ||
        uos_call4(UOS_SYS_WAITPID, (uint64_t)child, (uintptr_t)&status, 0, 0) != child ||
        (status != UOS_SIGTERM && status != UOS_SIGINT)) {
        return 21;
    }
    return 0;
}

static int x86_waitpid_check(void)
{
    int status = -1;
    int64_t child = uos_fork();
    if (!child) { exit(uos_sleep_ms(750) ? 1 : 42); }
    if (child < 0 || uos_call4(UOS_SYS_WAITPID, (uint64_t)child, (uintptr_t)&status, UOS_WNOHANG, 0) || status != -1 ||
        uos_call4(UOS_SYS_WAITPID, (uint64_t)child, (uintptr_t)&status, 2, 0) != UOS_ERROR ||
        uos_call4(UOS_SYS_WAITPID, (uint64_t)child, 1, 0, 0) != UOS_EFAULT ||
        uos_call4(UOS_SYS_WAITPID, (uint64_t)child, (uintptr_t)&status, 0, 0) != child || status != 42 << 8 ||
        uos_call4(UOS_SYS_WAITPID, (uint64_t)child, 0, UOS_WNOHANG, 0) != UOS_ECHILD) {
        return 19;
    }
    int64_t other = uos_fork();
    if (!other) { exit(128 + UOS_SIGTERM); }
    child = uos_fork();
    if (!child) {
        __asm__ volatile("ud2");
        exit(1);
    }
    if (child < 0 || other < 0 || uos_call4(UOS_SYS_WAITPID, (uint64_t)child, (uintptr_t)&status, 0, 0) != child ||
        status != UOS_SIGSEGV || uos_call4(UOS_SYS_WAITPID, UINT64_MAX, (uintptr_t)&status, 0, 0) != other ||
        status != (128 + UOS_SIGTERM) << 8 || uos_call4(UOS_SYS_WAITPID, UINT64_MAX, 0, UOS_WNOHANG, 0) != UOS_ECHILD) {
        return 20;
    }
    int result = x86_waitpid_cancel();
    if (result) { return result; }
    uos_puts("PASS: x86_64 waitpid reports child status, preserves pending and failed waits, and reaps once.\n");
    return 0;
}
#else
static int rv_waitpid_check(void)
{
    int status = -1;
    int64_t child = uos_fork();
    if (!child) { exit(42); }
    if (child < 0 || uos_call4(UOS_SYS_WAITPID, (uint64_t)child, 1, 0, 0) != UOS_EFAULT ||
        uos_call4(UOS_SYS_WAITPID, (uint64_t)child, (uintptr_t)&status, 2, 0) != UOS_ERROR) {
        return 19;
    }
    int64_t reaped = uos_call4(UOS_SYS_WAITPID, (uint64_t)child, (uintptr_t)&status, UOS_WNOHANG, 0);
    if (!reaped && status == -1) { reaped = uos_call4(UOS_SYS_WAITPID, (uint64_t)child, (uintptr_t)&status, 0, 0); }
    if (reaped != child || status != 42 << 8 ||
        uos_call4(UOS_SYS_WAITPID, (uint64_t)child, 0, UOS_WNOHANG, 0) != UOS_ECHILD) {
        return 19;
    }
    child = uos_fork();
    if (!child) {
        __asm__ volatile("unimp");
        exit(1);
    }
    if (child < 0 || uos_call4(UOS_SYS_WAITPID, UINT64_MAX, (uintptr_t)&status, 0, 0) != child ||
        status != UOS_SIGSEGV || uos_call4(UOS_SYS_WAITPID, UINT64_MAX, 0, UOS_WNOHANG, 0) != UOS_ECHILD) {
        return 20;
    }
    uos_puts("PASS: RV64 waitpid status, any-child selection and failed copyout preserve reaping rules.\n");
    return 0;
}

static int rv_cow_check(void)
{
    enum { PAGE = 4096 };
    int64_t address = uos_mmap(0, 3 * PAGE, UOS_READ | UOS_WRITE, UOS_MAP_ANON | UOS_MAP_PRIVATE, 0, 0);
    if (address < 0) { return 8; }
    char *memory = (void *)(uintptr_t)address;
    memory[PAGE - 1] = 'x';
    memory[PAGE] = 'y';
    memory[2 * PAGE] = 'z';
    if (uos_mprotect(memory, 3 * PAGE, UOS_READ)) { return 9; }
    for (unsigned repeat = 0; repeat < 8; ++repeat) {
        int64_t child = uos_fork();
        if (!child) {
            if (uos_getcwd(memory + PAGE - 1, 16) != UOS_EFAULT ||
                uos_mprotect(memory, 3 * PAGE, UOS_READ | UOS_WRITE) || uos_getcwd(memory + PAGE - 1, 16) < 1 ||
                memory[PAGE - 1] != '/') {
                return 10;
            }
            memory[2 * PAGE] = 'c';
            return memory[2 * PAGE] == 'c' && !uos_munmap(memory, 3 * PAGE) ? 42 : 11;
        }
        if (child < 0 || uos_wait((uint64_t)child) != 42 || memory[PAGE - 1] != 'x' || memory[PAGE] != 'y' ||
            memory[2 * PAGE] != 'z') {
            return 12;
        }
    }
    if (uos_mprotect(memory, 3 * PAGE, UOS_READ | UOS_WRITE) || uos_munmap(memory, 3 * PAGE)) { return 13; }

    /* Another nested fork may complete or hit the runtime's depth limit. */
    int64_t child = uos_fork();
    if (!child) {
        int64_t grandchild = uos_fork();
        if (!grandchild) {
            int64_t descendant = uos_fork();
            if (!descendant) { return 45; }
            return descendant == UOS_EBUSY || (descendant > 0 && uos_wait((uint64_t)descendant) == 45) ? 43 : 14;
        }
        return grandchild > 0 && uos_wait((uint64_t)grandchild) == 43 ? 44 : 15;
    }
    if (child < 0 || uos_wait((uint64_t)child) != 44) { return 16; }
    initialized = 29;
    return initialized == 29 ? 0 : 17;
}
#endif

static int pid_namespace_check(void)
{
    int64_t outside = uos_getpid();
    if (outside < 2) { return 1; }
    int64_t child = uos_clone_namespace(UOS_CLONE_NEWPID, NULL);
    if (child < 0) { return 1; }
    if (child) {
#if defined(__x86_64__)
        int result = -1;
        if (uos_call4(UOS_SYS_WAITPID, (uint64_t)child, (uintptr_t)&result, 0, 0) != child) { return 1; }
#else
        int result = (int)uos_wait((uint64_t)child);
#endif
        if (result || uos_getpid() != outside) { return 1; }
        return 0;
    }
    if (uos_getpid() != 1 || uos_gettid() != 1 ||
        uos_call4(UOS_SYS_WAITPID, (uint64_t)outside, 0, UOS_WNOHANG, 0) != UOS_ECHILD) {
        exit(1);
    }
    int64_t nested = uos_clone_namespace(UOS_CLONE_NEWPID, NULL);
    if (!nested) { exit(uos_getpid() != 1 || uos_gettid() != 1); }
    if (nested != 2 || uos_wait((uint64_t)nested)) { exit(2); }
    nested = uos_fork();
    if (!nested) { exit(uos_getpid() != 3 || uos_gettid() != 3); }
    if (nested != 3 || uos_wait((uint64_t)nested)) { exit(3); }
#if defined(__x86_64__)
    nested = uos_fork();
    if (!nested) {
        for (;;) { __asm__ volatile("pause"); }
    }
    if (nested != 4) { exit(4); }
#endif
    exit(0);
}

int app_main(void)
{
    volatile unsigned stack = 23;
#if defined(__x86_64__)
    const uintptr_t kernel_address = 0x100000, user_text = 0x100000000ULL;
    if (uos_argc() == 2) {
        char mode[16];
        return uos_arg(1, mode, sizeof(mode)) == 6 && mode[0] == 'r' && initialized == 17 && !zeroed ? 71 : 3;
    }
#else
    const uintptr_t kernel_address = 0x80200000, user_text = 0x40000000;
#endif
    if (uos_write((const void *)kernel_address, 1) != UOS_EFAULT || uos_getcwd((void *)user_text, 2) != UOS_EFAULT) {
        return 3;
    }
    int64_t pid = uos_fork();
    if (!pid) {
        if (stack != 23 || initialized != 17 || zeroed) { return 1; }
        stack = 42;
        initialized = 31;
        zeroed = 1;
        return stack == 42 && initialized == 31 && zeroed == 1 ? 42 : 1;
    }
    if (pid < 0 || uos_wait((uint64_t)pid) != 42 || stack != 23 || initialized != 17 || zeroed) { return 2; }
#if defined(__x86_64__)
    struct app_args args;
    if (!app_args_parse("/boot/FORKCHK.ELF reload", &args)) { return 4; }
    pid = uos_fork();
    if (!pid) {
        initialized = 29;
        zeroed = 1;
        struct app_args missing;
        if (!app_args_parse("/boot/MISSING.ELF", &missing)) { return 5; }
        int64_t failed_exec = uos_exec(&missing);
        if ((failed_exec != UOS_ENOENT && failed_exec != UOS_ERROR) || initialized != 29 || zeroed != 1) { return 5; }
        (void)uos_exec(&args);
        return 6;
    }
    if (pid < 0 || uos_wait((uint64_t)pid) != 71 || initialized != 17 || zeroed) { return 7; }
    int result = x86_waitpid_check();
    if (result) { return result; }
    if (pid_namespace_check()) {
        uos_puts("FAIL: x86_64 PID namespace lifecycle\n");
        return 18;
    }
    uos_puts("PASS: x86_64 PID namespace IDs, nested visibility and teardown.\n");
    uos_puts("PASS: x86_64 fork resumed a child with private stack and writable ELF data.\n");
    uos_puts("PASS: x86_64 exec replaced a child image and preserved the old image on failure.\n");
#else
    int result = rv_cow_check();
    if (result) { return result; }
    if (pid_namespace_check()) {
        uos_puts("FAIL: RV64 PID namespace lifecycle\n");
        return 18;
    }
    result = rv_waitpid_check();
    if (result) { return result; }
    uos_puts("PASS: RV64 PID namespace IDs, nested visibility and teardown.\n");
    uos_puts("PASS: RV64 fork resumed a child with private stack and writable ELF data.\n");
#endif
    return 0;
}
#else
#include <string.h>

static volatile unsigned marker = 17;

static int fail(unsigned line)
{
    char text[12];
    unsigned i = sizeof(text) - 1;
    text[i] = 0;
    do {
        text[--i] = (char)('0' + line % 10);
        line /= 10;
    } while (line);
    uos_puts("FAIL: fork check line ");
    uos_puts(text + i);
    uos_puts("\n");
    return 1;
}
#define CHECK(test) \
    do { \
        if (!(test)) { return fail(__LINE__); } \
    } while (0)

static _Noreturn void child_exit(unsigned code)
{
    (void)uos_call2(UOS_SYS_EXIT, code, 0);
    for (;;) {}
}

static int64_t fork_registers(bool *same)
{
    const uint64_t tls = 0x12345678ULL, fp = 0xa1b2c3d4e5f60718ULL, control = 1ULL << 22;
    uint64_t tls_after, fp_after, control_after;
    register uint64_t x0 __asm__("x0") = 0;
    register uint64_t x8 __asm__("x8") = UOS_SYS_FORK;
    __asm__ volatile(
        "mrs x9, tpidr_el0\n mrs x10, fpcr\n"
        "msr tpidr_el0, %[tls]\n fmov d31, %[fp]\n msr fpcr, %[control]\n svc #0\n"
        "mrs %[tls_after], tpidr_el0\n fmov %[fp_after], d31\n mrs %[control_after], fpcr\n"
        "msr tpidr_el0, x9\n msr fpcr, x10\n"
        : "+r"(x0), [tls_after] "=&r"(tls_after), [fp_after] "=&r"(fp_after), [control_after] "=&r"(control_after)
        : "r"(x8), [tls] "r"(tls), [fp] "r"(fp), [control] "r"(control)
        : "x9", "x10", "v31", "memory", "cc");
    *same = tls_after == tls && fp_after == fp && control_after == control;
    return (int64_t)x0;
}

static int rollback_checks(void)
{
    uint64_t reservation;
    CHECK(uos_vm_reserve(1, UOS_READ | UOS_WRITE, &reservation) > 0);
    CHECK(uos_fork() == UOS_EBUSY && !uos_vm_unmap(reservation));

    enum { LEGACY_COUNT = UOS_AARCH64_FILE_HANDLES / 2 };
    uint64_t legacy[LEGACY_COUNT];
    unsigned numbered[6];
    int64_t source = uos_open("/boot/HELLO.ELF", UOS_READ);
    CHECK(source > 0);
    legacy[0] = (uint64_t)source;
    for (unsigned i = 1; i < LEGACY_COUNT; ++i) {
        int64_t handle = uos_fd_dup(legacy[0], 0, 0);
        CHECK(handle > 0);
        legacy[i] = (uint64_t)handle;
    }
    for (unsigned i = 0; i < 6; ++i) {
        int64_t fd = uos_nfd_open("/boot/HELLO.ELF", UOS_READ);
        CHECK(fd >= 0);
        numbered[i] = (unsigned)fd;
    }
    CHECK(uos_fork() == UOS_ENOSPC);
    unsigned char byte;
    for (unsigned i = 0; i < LEGACY_COUNT; ++i) {
        CHECK(uos_pread(legacy[i], &byte, 1, 0) == 1 && byte == 0x7f && !uos_close(legacy[i]));
    }
    for (unsigned i = 0; i < 6; ++i) {
        CHECK(uos_nfd_read(numbered[i], &byte, 1) == 1 && byte == 0x7f && !uos_nfd_close(numbered[i]));
    }
    return 0;
}

static int copy_checks(void)
{
    enum { PAGE = 4096, ARG_OFFSET = PAGE - 3 };
    volatile unsigned char stack[5 * PAGE + 64];
    stack[0] = 9;
    stack[sizeof(stack) - 1] = 13;
    uint64_t parent = (uint64_t)uos_getpid();
    int64_t address = uos_alloc_pages(3), tail = uos_alloc_pages(2);
    CHECK(address > 0 && tail > 0);
    volatile unsigned char *heap = (void *)(uintptr_t)address, *trim = (void *)(uintptr_t)tail;
    heap[ARG_OFFSET] = 31;
    heap[PAGE] = 37;
    heap[2 * PAGE] = 41;
    trim[PAGE] = 53;
    int64_t handle = uos_open("/boot/SPIN.ELF", UOS_READ), fd = uos_nfd_open("/boot/HELLO.ELF", UOS_READ);
    CHECK(handle > 0 && fd >= 3 && uos_nfd_dup2((unsigned)fd, 11, UOS_CLOEXEC) == 11);
    CHECK(uos_chdir("/tmp") == 0);
    unsigned char byte;
    CHECK(uos_read((uint64_t)handle, &byte, 1) == 1 && byte == 0x7f);

    bool registers = false;
    int64_t child = fork_registers(&registers);
    CHECK(child >= 0 && registers && marker == 17 && stack[0] == 9 && stack[sizeof(stack) - 1] == 13);
    if (!child) {
        char cwd[16];
        CHECK((uint64_t)uos_getpid() != parent && uos_getcwd(cwd, sizeof(cwd)) == 4 && cwd[1] == 't');
        CHECK(uos_read((uint64_t)handle, &byte, 1) == 1 && byte == 'E' && !uos_close((uint64_t)handle));
        CHECK(!uos_nfd_close((unsigned)fd) && uos_nfd_read(11, &byte, 1) == 1 && byte == 0x7f);
        CHECK(uos_arg(0, (char *)heap + ARG_OFFSET, 64) > 3 && heap[ARG_OFFSET] == '/' && heap[PAGE] == 'o');
        CHECK(uos_resize_pages((void *)trim, 1) == 0 && !uos_free_pages((void *)trim));
        heap[2 * PAGE] = 59;
        stack[0] = 61;
        marker = 67;
        int64_t grandchild = uos_fork();
        CHECK(grandchild >= 0);
        if (!grandchild) {
            CHECK(marker == 67 && stack[0] == 61);
            marker = 71;
            child_exit(7);
        }
        CHECK(uos_wait((uint64_t)grandchild) == 7 && marker == 67);
        CHECK(!uos_free_pages((void *)heap) && !uos_nfd_close(11));
        child_exit(0);
    }
    CHECK(uos_wait((uint64_t)child) == 0 && marker == 17 && stack[0] == 9);
    CHECK(heap[ARG_OFFSET] == 31 && heap[PAGE] == 37 && heap[2 * PAGE] == 41 && trim[PAGE] == 53);
    CHECK(uos_read((uint64_t)handle, &byte, 1) == 1 && byte == 'L' && !uos_close((uint64_t)handle));
    CHECK(uos_nfd_read((unsigned)fd, &byte, 1) == 1 && byte == 'E');
    heap[2 * PAGE] = 73;

    struct app_args args;
    CHECK(app_args_parse("/boot/FORKCHK.ELF after-exec", &args));
    child = uos_fork();
    CHECK(child >= 0);
    if (!child) {
        (void)uos_exec(&args);
        return fail(__LINE__);
    }
    CHECK(uos_wait((uint64_t)child) == 0 && uos_nfd_read(11, &byte, 1) == 1 && byte == 'L');
    CHECK(!uos_nfd_close(11) && !uos_nfd_close((unsigned)fd));
    CHECK(!uos_free_pages((void *)heap) && !uos_free_pages((void *)trim));
    return 0;
}

/* Run as the only foreground app with a 20-page foreground budget. */
static int budget_checks(void)
{
    int64_t memory = uos_alloc_pages(2), file = uos_open("/boot/HELLO.ELF", UOS_READ);
    CHECK(memory > 0 && file > 0);
    volatile unsigned char *bytes = (void *)(uintptr_t)memory;
    bytes[0] = 19;
    bytes[4096] = 23;
    CHECK(uos_resize_pages((void *)bytes, 16) == UOS_ENOMEM);
    uint64_t token = 0;
    CHECK(uos_vm_create(0, 16, 0, &token) == UOS_ENOMEM && !token);
    CHECK(uos_fork() == UOS_ENOMEM && bytes[0] == 19 && bytes[4096] == 23);

    struct app_args args;
    CHECK(app_args_parse("/boot/ELFCHK.ELF", &args));
    CHECK(uos_spawn(&args, 2) == UOS_ENOMEM && uos_exec(&args) == UOS_ENOMEM);
    unsigned char first;
    CHECK(uos_read((uint64_t)file, &first, 1) == 1 && first == 0x7f && !uos_close((uint64_t)file));
    struct uos_memory_pressure pressure;
    CHECK(!uos_memory_pressure(&pressure) && pressure.quota_failures == 2);
    CHECK(uos_resize_pages((void *)bytes, 1) == 0 && bytes[0] == 19 && !uos_free_pages((void *)bytes));
    int64_t lazy = uos_vm_reserve(1, UOS_READ | UOS_WRITE, &token);
    CHECK(lazy > 0 && token);
    volatile unsigned char *data = (void *)(uintptr_t)lazy;
    CHECK(!*data);
    *data = 29;
    CHECK(*data == 29 && !uos_vm_unmap(token));

    CHECK(app_args_parse("/boot/HELLO.ELF", &args));
    uos_puts("PASS: quota rollback preserves heap, VM, fork, spawn and exec state.\n");
    (void)uos_exec(&args);
    return fail(__LINE__);
}

static int region_checks(void)
{
    int pipe[2];
    int64_t receiver = uos_socket(UOS_AF_UNIX, UOS_SOCK_DGRAM, 0);
    int64_t sender = uos_socket(UOS_AF_UNIX, UOS_SOCK_DGRAM, 0);
    CHECK(
        receiver >= 0 && sender >= 0 && !uos_bind((unsigned)receiver, "/tmp/fork-check-socket") &&
        !uos_connect((unsigned)sender, "/tmp/fork-check-socket") && !uos_pipe(pipe, 0));
    int64_t backing = uos_open("/tmp/fork-shared", UOS_READ | UOS_WRITE | UOS_CREATE | UOS_EXCL);
    CHECK(backing > 0 && uos_write_file((uint64_t)backing, "s", 1) == 1);
    int64_t shared = uos_mmap(NULL, 1, UOS_READ | UOS_WRITE, UOS_MAP_SHARED, (uint64_t)backing, 0);
    int64_t private = uos_mmap(NULL, 8192, UOS_READ | UOS_WRITE, UOS_MAP_PRIVATE | UOS_MAP_ANON, 0, 0);
    CHECK(shared > 0 && private > 0 && !uos_close((uint64_t)backing));
    volatile char *a = (void *)(uintptr_t)shared, *b = (void *)(uintptr_t)private;
    a[0] = 's';
    b[0] = 'p';
    int64_t pid = uos_fork();
    CHECK(pid >= 0);
    if (!pid) {
        CHECK(!uos_nfd_close((unsigned)pipe[0]) && !uos_nfd_close((unsigned)receiver));
        CHECK(a[0] == 's' && b[0] == 'p' && !b[4096]);
        a[0] = 'S';
        b[0] = 'P';
        b[4096] = 'T';
        CHECK(uos_nfd_write((unsigned)pipe[1], "P", 1) == 1 && uos_nfd_write((unsigned)sender, "S", 1) == 1);
        child_exit(0);
    }
    CHECK(!uos_nfd_close((unsigned)pipe[1]) && !uos_nfd_close((unsigned)sender));
    CHECK(uos_wait((uint64_t)pid) == 0 && a[0] == 'S' && b[0] == 'p' && !b[4096]);
    char byte;
    CHECK(uos_nfd_read((unsigned)pipe[0], &byte, 1) == 1 && byte == 'P');
    CHECK(uos_nfd_read((unsigned)pipe[0], &byte, 1) == 0 && !uos_nfd_close((unsigned)pipe[0]));
    CHECK(uos_nfd_read((unsigned)receiver, &byte, 1) == 1 && byte == 'S' && !uos_nfd_close((unsigned)receiver));
    CHECK(!uos_munmap((void *)a, 4096) && !uos_munmap((void *)b, 8192) && !uos_remove("/tmp/fork-shared", 0));
    uos_puts("PASS: fork inherits shared and private mappings, pipes and local sockets with clean closure.\n");
    return 0;
}

/* forkchk storm: fork 100 children one after another; each exits at once
 * with a code the parent checks (task 531). Several at once on four CPUs
 * check that pages, handles and ASIDs return to their baseline. */
static int storm(void)
{
    enum { STORM = 100 };
    for (unsigned i = 0; i < STORM; ++i) {
        int64_t child = uos_fork();
        if (!child) { child_exit(1 + i % 100); }
        CHECK(child > 0 && uos_wait((uint64_t)child) == (int64_t)(1 + i % 100));
    }
    uos_puts("PASS: fork storm reaped 100 children with their exit codes.\n");
    return 0;
}

/* Block until the parent closes the pipe. An empty pipe reads as UOS_EAGAIN. */
static void wide_child(unsigned reader)
{
    char byte;
    int64_t got;
    while ((got = uos_nfd_read(reader, &byte, 1)) == UOS_EAGAIN) {
        struct uos_poll_fd wait = {.fd = (int)reader, .events = UOS_EVENT_READ};
        if (uos_poll(&wait, 1, UOS_WAIT_MAX_MS) < 0) { break; }
    }
    child_exit(got == 0 ? 0 : 3);
}

/* forkchk wide: keep 300 children alive at once, blocked on a pipe, so
 * more than 255 address spaces need ASIDs together (task 541). */
static int wide(void)
{
    enum { WIDE = 300 };
    int pipe_fds[2];
    CHECK(!uos_pipe(pipe_fds, 0));
    static int64_t children[WIDE];
    for (unsigned i = 0; i < WIDE; ++i) {
        int64_t child = uos_fork();
        if (!child) {
            (void)uos_nfd_close((unsigned)pipe_fds[1]);
            wide_child((unsigned)pipe_fds[0]);
        }
        CHECK(child > 0);
        children[i] = child;
    }
    uos_puts("forkchk: 300 children live\n");
    CHECK(!uos_nfd_close((unsigned)pipe_fds[1]));
    for (unsigned i = 0; i < WIDE; ++i) { CHECK(uos_wait((uint64_t)children[i]) == 0); }
    uos_puts("PASS: 300 children were live at once and exited cleanly.\n");
    return 0;
}

int app_main(void)
{
    if (uos_argc() == 2) {
        char mode[16];
        if (uos_arg(1, mode, sizeof(mode)) > 0) {
            if (!strcmp(mode, "wide")) { return wide(); }
            if (!strcmp(mode, "storm")) { return storm(); }
            if (!strcmp(mode, "budget")) { return budget_checks(); }
            if (!strcmp(mode, "regions")) { return region_checks(); }
        }
        struct uos_memory_info memory;
        unsigned char byte;
        CHECK(uos_nfd_read(11, &byte, 1) == UOS_EBADF && !uos_memory_info(&memory) && !memory.live_pages);
        return 0;
    }
    if (rollback_checks() || copy_checks()) { return 1; }
    uos_puts("PASS: fork context, private heap and stack, file inheritance and failure cleanup.\n");
    return 0;
}
#endif
