#include "user.h"

enum { PAGE = 4096, LARGE_BYTES = 16384, READ_WRITE = UOS_READ | UOS_WRITE };
static const char large[] = "/boot/LARGE.BIN";
static const char app[] = "/boot/VMCHK.ELF";
static const char boot_file[] = "/boot/SHELL.ELF";

static int failed(unsigned line)
{
    char number[12];
    unsigned at = sizeof(number) - 1;
    number[at] = 0;
    do {
        number[--at] = (char)('0' + line % 10);
        line /= 10;
    } while (line);
    uos_puts("FAIL: VMCHK line ");
    uos_puts(number + at);
    uos_puts("\n");
    return 1;
}
#define CHECK(test) \
    do { \
        if (!(test)) { return failed(__LINE__); } \
    } while (0)

static void word(struct app_args *a, const char *s)
{
    a->offset[a->count++] = a->used;
    do {
        a->bytes[a->used++] = *s;
    } while (*s++);
}
static struct app_args command(const char *mode)
{
    struct app_args a = {0};
    word(&a, app);
    word(&a, mode);
    return a;
}
static int64_t start(const char *mode)
{
    struct app_args a = command(mode);
    return uos_spawn(&a, 8);
}
static unsigned char pattern(unsigned offset) { return (unsigned char)(offset * 29 + 7); }

static int file_checks(void)
{
    int64_t h = uos_open(large, UOS_READ);
    uint64_t token = 0, unused = 0;
    CHECK(h > 0 && uos_seek((uint64_t)h, 17, UOS_SEEK_SET) == 17);
    CHECK(uos_vm_file((uint64_t)h, LARGE_BYTES + 1, 1, UOS_READ, &unused) == UOS_ERROR && !unused);
    CHECK(uos_vm_file((uint64_t)h, 0, 1, UOS_WRITE, &unused) == UOS_ERROR && !unused);
    CHECK(uos_vm_file((uint64_t)h, 0, 1, UOS_READ, 0) == UOS_EFAULT);
    int64_t addr = uos_vm_file((uint64_t)h, 4093, 5000, UOS_READ, &token);
    CHECK(addr > 0 && token);
    unsigned char *view = (void *)(uintptr_t)addr;
    for (unsigned i = 0; i < PAGE * 2; ++i) { CHECK(view[i] == (i < 5000 ? pattern(4093 + i) : 0)); }
    struct uos_vm_info info;
    CHECK(
        !uos_vm_info(0, &info) && info.count == 1 && info.pages == 2 && info.entries[0].file_offset == 4093 &&
        info.entries[0].bytes == 5000 && info.entries[0].flags == UOS_VM_FILE_BACKED &&
        info.entries[0].address == (uint64_t)addr && info.entries[0].token == token &&
        info.entries[0].rights == UOS_READ && info.entries[0].ceiling == UOS_READ);
    CHECK(
        uos_vm_protect(token, READ_WRITE) == UOS_EACCES && uos_pread((uint64_t)h, view, 1, 0) == UOS_EFAULT &&
        !uos_vm_unmap(token));
    addr = uos_vm_file((uint64_t)h, LARGE_BYTES - 3, PAGE + 5, READ_WRITE, &token);
    CHECK(addr > 0);
    view = (void *)(uintptr_t)addr;
    for (unsigned i = 0; i < PAGE * 2; ++i) { CHECK(view[i] == (i < 3 ? pattern(LARGE_BYTES - 3 + i) : 0)); }
    view[0] = 'x';
    view[PAGE] = 'y';
    CHECK(
        !uos_vm_protect(token, UOS_READ) && !uos_vm_info(0, &info) && info.entries[0].rights == UOS_READ &&
        info.entries[0].ceiling == READ_WRITE && uos_pread((uint64_t)h, view, 1, 0) == UOS_EFAULT);
    struct uos_file_info file;
    unsigned char before = 0;
    CHECK(
        uos_pread((uint64_t)h, &before, 1, LARGE_BYTES - 3) == 1 && before == pattern(LARGE_BYTES - 3) &&
        !uos_fstat((uint64_t)h, &file) && file.offset == 17 && !uos_close((uint64_t)h));
    CHECK(uos_vm_file((uint64_t)h, 0, 1, UOS_READ, &unused) == UOS_EBADF && !unused);
    CHECK(!uos_vm_protect(token, READ_WRITE) && view[0] == 'x' && view[PAGE] == 'y');
    view[PAGE] = 'z';
    CHECK(!uos_vm_unmap(token) && uos_write(view, 1) == UOS_EFAULT);

    const char *path = "/tmp/vmchk36";
    int64_t writer = uos_open(path, UOS_WRITE | UOS_CREATE | UOS_EXCL);
    CHECK(writer > 0 && uos_vm_file((uint64_t)writer, 0, 1, UOS_READ, &unused) == UOS_EACCES && !unused);
    CHECK(uos_write_file((uint64_t)writer, "ram", 3) == 3 && !uos_close((uint64_t)writer));
    h = uos_open(path, UOS_READ);
    CHECK(h > 0);
    addr = uos_vm_file((uint64_t)h, 0, PAGE * UOS_VM_MAX_PAGES, UOS_READ, &token);
    CHECK(addr > 0 && !uos_close((uint64_t)h) && !uos_remove(path, 0));
    view = (void *)(uintptr_t)addr;
    CHECK(
        view[0] == 'r' && view[2] == 'm' && !view[3] && !view[PAGE * UOS_VM_MAX_PAGES - 1] &&
        uos_vm_create(0, 17, 0, &unused) == UOS_ENOSPC && !unused && !uos_vm_unmap(token));
    return 0;
}

static int lazy_lifecycle(char mode)
{
    int64_t handle = uos_open(boot_file, UOS_READ);
    uint64_t token;
    CHECK(handle > 0);
    int64_t address = uos_vm_boot_file((uint64_t)handle, 0, 16, &token);
    CHECK(address > 0 && !uos_close((uint64_t)handle));
    volatile unsigned char *view = (void *)(uintptr_t)address;
    if (mode == 'w') { *view = 0; }
    if (mode == 'n') {
        CHECK(*view == 0x7f);
        __asm__ volatile("blr %0" ::"r"(view) : "x30", "memory");
    }
    if (mode == 'z') {
        struct app_args next = command("clear");
        (void)uos_exec(&next);
    }
    return failed(__LINE__);
}

static bool lazy_fault(const char *mode, unsigned ec, unsigned fsc)
{
    int64_t child = start(mode);
    if (child <= 0) { return false; }
    uint64_t pid = (uint64_t)child;
    struct uos_fault_info fault;
    int64_t result;
    while ((result = uos_child_fault(pid, &fault)) == UOS_EAGAIN) {
        if (uos_sleep_ms(10)) { return false; }
    }
    return uos_wait(pid) == 125 && !result && fault.reason == UOS_STOP_FAULT && (fault.flags & UOS_FAULT_FAR_VALID) &&
        (fault.esr >> 26) == ec && ((fault.esr & 63) == fsc || (fsc == 7 && (fault.esr & 63) == 6)) &&
        (ec != 0x24 || (fault.esr & (1u << 6)));
}

static int lazy_checks(void)
{
    int64_t handle = uos_open(boot_file, UOS_READ);
    uint64_t token, unused = 0;
    struct uos_file_info file;
    CHECK(handle > 0 && !uos_fstat((uint64_t)handle, &file) && file.bytes > PAGE * 2);
    CHECK(uos_vm_boot_file((uint64_t)handle, file.bytes + 1, 1, &unused) == UOS_ERROR && !unused);
    CHECK(uos_vm_boot_file((uint64_t)handle, 0, 1, 0) == UOS_EFAULT);
    CHECK(uos_seek((uint64_t)handle, 17, UOS_SEEK_SET) == 17);
    unsigned char expected, first;
    CHECK(uos_pread((uint64_t)handle, &first, 1, 13) == 1);
    CHECK(uos_pread((uint64_t)handle, &expected, 1, PAGE + 16) == 1);
    int64_t address = uos_vm_boot_file((uint64_t)handle, 13, PAGE + 8, &token);
    CHECK(address > 0 && token);
    volatile unsigned char *view = (void *)(uintptr_t)address;
    struct uos_vm_info info;
    CHECK(!uos_vm_info(0, &info) && info.count == 1 && info.pages == 2);
    const struct uos_vm_entry *entry = &info.entries[0];
    CHECK(
        entry->flags == (UOS_VM_DEMAND | UOS_VM_FILE_BACKED) && !entry->resident_pages && entry->rights == UOS_READ &&
        entry->ceiling == UOS_READ && entry->file_offset == 13 && entry->bytes == PAGE + 8);
    CHECK(
        uos_vm_protect(token, READ_WRITE) == UOS_EACCES &&
        uos_pread((uint64_t)handle, (void *)view, 1, 0) == UOS_EFAULT);
    CHECK(!uos_vm_info(0, &info) && !entry->resident_pages);
    /* A read at the rounded end of a missing page sees zero padding. */
    CHECK(!view[PAGE * 2 - 1] && view[PAGE + 3] == expected);
    CHECK(!uos_vm_info(0, &info) && entry->resident_pages == 1);
    CHECK(!uos_fstat((uint64_t)handle, &file) && file.offset == 17 && !uos_close((uint64_t)handle));
    struct uos_fd_table files;
    CHECK(!uos_fd_list(&files) && !files.count);
    CHECK(view[0] == first && !uos_vm_info(0, &info) && entry->resident_pages == 2);
    CHECK(uos_vm_boot_file((uint64_t)handle, 0, 1, &unused) == UOS_EBADF && !unused && !uos_vm_unmap(token));
    CHECK(!uos_vm_info(0, &info) && !info.count && uos_write((const void *)view, 1) == UOS_EFAULT);

    handle = uos_open(boot_file, UOS_READ);
    CHECK(handle > 0 && uos_pread((uint64_t)handle, &expected, 1, file.bytes - 2) == 1);
    address = uos_vm_boot_file((uint64_t)handle, file.bytes - 2, PAGE + 1, &token);
    CHECK(address > 0 && !uos_close((uint64_t)handle));
    view = (void *)(uintptr_t)address;
    CHECK(!view[PAGE] && view[0] == expected && !view[2] && !uos_vm_unmap(token));
    handle = uos_open("/etc/hostname", UOS_READ);
    CHECK(
        handle > 0 && uos_vm_boot_file((uint64_t)handle, 0, 1, &unused) == UOS_EACCES && !unused &&
        !uos_close((uint64_t)handle));

    uint64_t held[UOS_AARCH64_FILE_HANDLES];
    handle = uos_open(boot_file, UOS_READ);
    CHECK(handle > 0);
    held[0] = (uint64_t)handle;
    unsigned count = 1;
    for (; count < UOS_AARCH64_FILE_HANDLES; ++count) {
        handle = uos_fd_dup(held[0], 0, 0);
        if (handle == UOS_ENOSPC) { break; }
        CHECK(handle > 0);
        held[count] = (uint64_t)handle;
    }
    CHECK(
        count >= 64 && uos_vm_boot_file(held[0], 0, 1, &unused) == UOS_ENOSPC && !unused && !uos_vm_info(0, &info) &&
        !info.count);
    CHECK(!uos_close(held[--count]));
    address = uos_vm_boot_file(held[0], 0, 1, &token);
    CHECK(address > 0);
    for (unsigned i = 0; i < count; ++i) { CHECK(!uos_close(held[i])); }
    CHECK(*(const volatile unsigned char *)(uintptr_t)address == 0x7f && !uos_vm_unmap(token));

    CHECK(lazy_fault("write", 0x24, 7));
    CHECK(lazy_fault("nx", 0x20, 15));
    int64_t child = start("zero-exec");
    CHECK(child > 0 && uos_wait((uint64_t)child) == 0);
    uos_puts("PASS: demand-backed boot reads, padding, permissions, descriptor lifetime and exec cleanup.\n");
    return 0;
}

static uint64_t parent_pid(void)
{
    struct uos_process_table table;
    if (uos_processes(&table) || table.count > UOS_PROCESS_MAX) { return 0; }
    for (unsigned i = 0; i < table.count; ++i) {
        if (table.entries[i].flags & UOS_PROCESS_SELF) { return table.entries[i].parent_pid; }
    }
    return 0;
}
static int64_t send(uint64_t peer, uint64_t value)
{
    struct uos_message message = {.peer = peer, .bytes = 8};
    for (unsigned i = 0; i < 8; ++i) { message.data[i] = (unsigned char)(value >> (8 * i)); }
    return uos_ipc_send(&message, 2000);
}
static uint64_t receive(uint64_t peer)
{
    struct uos_message message;
    if (uos_ipc_recv(peer, &message, 2000) || message.bytes != 8 || message.peer != peer || message.handle) {
        return 0;
    }
    uint64_t value = 0;
    for (unsigned i = 0; i < 8; ++i) { value |= (uint64_t)message.data[i] << (8 * i); }
    return value;
}

static int peer_check(char mode)
{
    uint64_t parent = parent_pid(), token = receive(parent);
    CHECK(parent && token);
    if (mode == 'p') { return uos_vm_map(token) == UOS_ENOENT ? 0 : failed(__LINE__); }
    int64_t addr = uos_vm_map(token);
    CHECK(addr > 0 && uos_vm_revoke(token) == UOS_ENOENT);
    if (mode == 'b') {
        CHECK(!send(parent, 1));
        CHECK(uos_ipc_recv(parent, (struct uos_message *)(uintptr_t)addr, 2000) == UOS_EFAULT);
        return 0;
    }
    CHECK(uos_vm_protect(token, READ_WRITE) == UOS_EACCES && !send(parent, 1) && receive(parent) == 1);
    CHECK(uos_vm_map(token) == UOS_ENOENT && uos_vm_protect(token, UOS_READ) == UOS_ENOENT);
    return *(const volatile unsigned char *)(uintptr_t)addr;
}

static int share(const char *mode, unsigned rights)
{
    int64_t child = start(mode);
    CHECK(child > 0);
    uint64_t pid = (uint64_t)child, token;
    int64_t addr = uos_vm_create(pid, 1, rights, &token);
    CHECK(addr > 0);
    unsigned char *view = (void *)(uintptr_t)addr;
    view[0] = 73;
    struct uos_vm_info info;
    if (mode[0] == 'p') {
        CHECK(!uos_vm_revoke(token) && !send(pid, token));
    } else {
        CHECK(!send(pid, token) && receive(pid) == 1);
        CHECK(
            !uos_vm_info(pid, &info) && info.count == 1 && info.entries[0].rights == rights &&
            info.entries[0].flags == (UOS_VM_SHARED | UOS_VM_PEER) && !info.entries[0].token &&
            !info.entries[0].address);
        if (mode[0] == 'b') {
            struct uos_child_info child_info;
            do {
                CHECK(!uos_child_poll(pid, &child_info) && !child_info.finished);
            } while (child_info.state != UOS_PROCESS_IPC_RECV && !uos_yield());
            CHECK(child_info.state == UOS_PROCESS_IPC_RECV);
        }
        CHECK(!uos_vm_revoke(token) && !uos_vm_info(pid, &info) && !info.count);
        if (mode[0] == 'r') { CHECK(!send(pid, 1)); }
    }
    CHECK(
        uos_wait(pid) == (mode[0] == 'r' ? 125 : 0) && view[0] == 73 && uos_vm_revoke(token) == UOS_ENOENT &&
        !uos_vm_unmap(token));
    return 0;
}

static int lifecycle(char mode)
{
    struct uos_vm_info info;
    if (mode == 'c') { return !uos_vm_info(0, &info) && !info.count ? 0 : failed(__LINE__); }
    int64_t h = uos_open(large, UOS_READ);
    uint64_t token;
    CHECK(h > 0);
    int64_t addr = uos_vm_file((uint64_t)h, 0, 1, READ_WRITE, &token);
    CHECK(addr > 0 && !uos_close((uint64_t)h));
    if (mode == 'f') {
        CHECK(!uos_vm_protect(token, UOS_READ));
        *(volatile unsigned char *)(uintptr_t)addr = 'x';
        return failed(__LINE__);
    }
    if (mode == 'h') { return uos_signal_wait(10000) < 0; }
    struct app_args next = command("clear");
    (void)uos_exec(&next);
    return failed(__LINE__);
}

static int huge_checks(void)
{
    const unsigned flags = UOS_MAP_ANON | UOS_MAP_PRIVATE | UOS_MAP_HUGETLB;
    CHECK(uos_mmap(0, 4096, READ_WRITE, flags, 0, 0) < 0);
    int64_t address = uos_mmap(0, UOS_HUGE_PAGE_SIZE, READ_WRITE, flags, 0, 0);
    CHECK(address > 0 && !(address % UOS_HUGE_PAGE_SIZE));
    volatile unsigned char *block = (void *)(uintptr_t)address;
    CHECK(block[0] == 0 && block[UOS_HUGE_PAGE_SIZE - 1] == 0);
    block[0] = 17;
    block[UOS_HUGE_PAGE_SIZE - 1] = 53;
    CHECK(uos_mprotect((void *)(uintptr_t)(address + 4096), 4096, UOS_READ) < 0);
    CHECK(!uos_mprotect((void *)(uintptr_t)address, UOS_HUGE_PAGE_SIZE, UOS_READ));
    CHECK(block[UOS_HUGE_PAGE_SIZE - 1] == 53);
    CHECK(!uos_mprotect((void *)(uintptr_t)address, UOS_HUGE_PAGE_SIZE, READ_WRITE));
    int64_t child = uos_fork();
    CHECK(child >= 0);
    if (!child) {
        CHECK(block[0] == 17 && block[UOS_HUGE_PAGE_SIZE - 1] == 53);
        block[0] = 22;
        return 0;
    }
    CHECK(!uos_wait((uint64_t)child) && block[0] == 17);
    CHECK(!uos_munmap((void *)(uintptr_t)address, UOS_HUGE_PAGE_SIZE));
    uos_puts("PASS: EL0 huge-page faults, full-block protection, fork isolation and release.\n");
    return 0;
}

static int jit_checks(void)
{
    const unsigned anon = UOS_MAP_PRIVATE | UOS_MAP_ANON, rx = UOS_READ | UOS_PROT_EXEC;
    int64_t ordinary = uos_mmap(0, PAGE, READ_WRITE, anon, 0, 0);
    CHECK(ordinary > 0 && uos_mprotect((void *)(uintptr_t)ordinary, PAGE, rx) == UOS_EACCES);
    CHECK(!uos_munmap((void *)(uintptr_t)ordinary, PAGE));
    CHECK(uos_mmap(0, PAGE, rx, anon | UOS_MAP_JIT, 0, 0) < 0);
    int64_t address = uos_mmap(0, 2 * PAGE, READ_WRITE, anon | UOS_MAP_JIT, 0, 0);
    CHECK(address > 0);
    volatile uint32_t *code = (void *)(uintptr_t)address;
    code[0] = 0x52800540; /* mov w0, #42 */
    code[1] = 0xd65f03c0; /* ret */
    CHECK(uos_mprotect((void *)(uintptr_t)address, 2 * PAGE, rx) == UOS_EFAULT);
    code[PAGE / sizeof(*code)] = 0xd65f03c0;
    CHECK(uos_mprotect((void *)(uintptr_t)address, 2 * PAGE, rx | UOS_WRITE) < 0);
    CHECK(!uos_mprotect((void *)(uintptr_t)address, 2 * PAGE, rx));
    CHECK(uos_mprotect((void *)(uintptr_t)address, 2 * PAGE, READ_WRITE) == UOS_EACCES);
    unsigned (*entry)(void) = (unsigned (*)(void))(uintptr_t)address;
    CHECK(entry() == 42 && !uos_munmap((void *)(uintptr_t)address, 2 * PAGE));
    uos_puts("PASS: one-way JIT W^X protects complete resident anonymous regions.\n");
    return 0;
}

int app_main(void)
{
    if (uos_argc() > 1) {
        char mode[16];
        CHECK(uos_arg(1, mode, sizeof(mode)) > 0);
        if (mode[0] == 'l') { return lazy_checks(); }
        if (mode[0] == 'H') { return huge_checks(); }
        if (mode[0] == 'j') { return jit_checks(); }
        if (mode[0] == 'w' || mode[0] == 'n' || mode[0] == 'z') { return lazy_lifecycle(mode[0]); }
        if (mode[0] == 'p' || mode[0] == 'r' || mode[0] == 'b') { return peer_check(mode[0]); }
        return lifecycle(mode[0]);
    }
    if (file_checks() || share("pending", UOS_READ) || share("reader", UOS_READ) || share("blocked", READ_WRITE)) {
        return 1;
    }
    int64_t child = start("fault");
    CHECK(child > 0 && uos_wait((uint64_t)child) == 125);
    child = start("exec");
    CHECK(child > 0 && !uos_wait((uint64_t)child));
    struct uos_vm_info info;
    CHECK(uos_vm_info(0, 0) == UOS_EFAULT && !uos_vm_info(0, &info) && !info.count && !info.pages);
    uos_puts("PASS: file windows, private writes, protection, shared revocation, VM inventory and cleanup.\n");
    return 0;
}
