#include "user.h"
#include "libc.h"

static bool read_prefix(const char *path, const char *prefix)
{
    int64_t fd = uos_open(path, UOS_READ);
    if (fd < 0) { return false; }
    char buffer[160];
    int64_t n = uos_read((uint64_t)fd, buffer, sizeof(buffer) - 1);
    bool ok = n > 0 && (size_t)n >= strlen(prefix) && !memcmp(buffer, prefix, strlen(prefix));
    return !uos_close((uint64_t)fd) && ok;
}
static int namespace_check(bool virtio)
{
    char path[64];
    if (!read_prefix("/proc/meminfo", "MemTotal:") || !read_prefix("/proc/cpuinfo", "processor") ||
        !read_prefix("/proc/mounts", "ramfs /") || !read_prefix("/proc/net/tcp", " sl ") ||
        !read_prefix("/proc/uptime", "")) {
        return 1;
    }
    if (snprintf(path, sizeof(path), "/proc/%llu/status", (unsigned long long)uos_getpid()) < 0 ||
        !read_prefix(path, "Name:")) {
        return 2;
    }
    if (snprintf(path, sizeof(path), "/proc/%llu/maps", (unsigned long long)uos_getpid()) < 0 ||
        !read_prefix(path, "00")) {
        return 3;
    }
    char data[32];
    int64_t fd = uos_nfd_open("/dev/null", UOS_READ | UOS_WRITE);
    if (fd < 0 || uos_nfd_read((unsigned)fd, data, sizeof(data)) || uos_nfd_write((unsigned)fd, "sink", 4) != 4 ||
        uos_ioctl((unsigned)fd, UOS_IOCTL_TTY_SIZE, data, sizeof(struct uos_tty_size)) != UOS_ENOTTY ||
        uos_nfd_close((unsigned)fd)) {
        return 4;
    }
    fd = uos_nfd_open("/dev/zero", UOS_READ);
    if (fd < 0 || uos_nfd_read((unsigned)fd, data, sizeof(data)) != sizeof(data)) { return 5; }
    for (unsigned i = 0; i < sizeof(data); ++i) {
        if (data[i]) { return 5; }
    }
    if (uos_nfd_close((unsigned)fd)) { return 5; }
    fd = uos_nfd_open("/dev/random", UOS_READ);
    if (fd < 0 || uos_nfd_read((unsigned)fd, data, sizeof(data)) != sizeof(data) || uos_nfd_close((unsigned)fd)) {
        return 6;
    }
    fd = uos_nfd_open("/dev/tty", UOS_READ | UOS_WRITE);
    struct uos_tty_size size;
    if (fd < 0 || uos_ioctl((unsigned)fd, UOS_IOCTL_TTY_SIZE, &size, sizeof(size)) || !size.columns || !size.rows ||
        uos_nfd_close((unsigned)fd)) {
        return 7;
    }
    fd = uos_nfd_open("/dev/console", UOS_WRITE);
    if (fd < 0 || uos_nfd_write((unsigned)fd, "device console ok\n", 18) != 18 || uos_nfd_close((unsigned)fd)) {
        return 8;
    }
    fd = uos_nfd_open("/dev/vda", UOS_READ);
    if (virtio) {
        uint64_t capacity;
        unsigned char magic[2];
        if (fd < 0 || uos_ioctl((unsigned)fd, UOS_IOCTL_BLOCK_BYTES, &capacity, sizeof(capacity)) || capacity < 512 ||
            uos_nfd_seek((unsigned)fd, 510, 0) != 510 || uos_nfd_read((unsigned)fd, magic, 2) != 2 ||
            magic[0] != 0x55 || magic[1] != 0xaa || uos_nfd_close((unsigned)fd)) {
            return 9;
        }
    } else if (fd >= 0) {
        return 9;
    }
    uos_puts("PASS: live proc files, process maps, device I/O and checked ioctl.\n");
    return 0;
}
static int links(const char *directory, bool reopen)
{
    char file[64], alias[64], symbol[64], loop[64];
    if (snprintf(file, sizeof(file), "%s/item", directory) < 0 ||
        snprintf(alias, sizeof(alias), "%s/hard", directory) < 0 ||
        snprintf(symbol, sizeof(symbol), "%s/sym", directory) < 0 ||
        snprintf(loop, sizeof(loop), "%s/loop", directory) < 0) {
        return 10;
    }
    struct uos_file_metadata first, second;
    if (reopen) {
        if (!read_prefix(symbol, "after") || uos_vfs_control(UOS_VFS_STAT, alias, (uintptr_t)&first, 0) ||
            first.links != 1 || !first.inode || (first.mode & 0777) != 0600 || !first.created ||
            first.modified < first.created) {
            return 11;
        }
        uos_puts("PASS: v6 hard link, symbolic link, and inode mode survived remount.\n");
        return 0;
    }
    if (uos_mkdir(directory) || uos_call2(UOS_SYS_VFS_CONTROL, UOS_VFS_UMASK, 077) < 0 ||
        uos_replace(file, "before", 6) != 6 || uos_vfs_control(UOS_VFS_LINK, file, (uintptr_t)alias, strlen(alias)) ||
        uos_vfs_control(UOS_VFS_SYMLINK, "hard", (uintptr_t)symbol, strlen(symbol)) ||
        uos_vfs_control(UOS_VFS_SYMLINK, "loop", (uintptr_t)loop, strlen(loop))) {
        return 12;
    }
    if (uos_vfs_control(UOS_VFS_STAT, file, (uintptr_t)&first, 0) ||
        uos_vfs_control(UOS_VFS_STAT, symbol, (uintptr_t)&second, 0) || first.inode != second.inode || !first.inode ||
        first.links != 2 || second.links != 2 || (first.mode & 0777) != 0600 || !first.created ||
        first.modified < first.created) {
        return 13;
    }
    if (uos_vfs_control(UOS_VFS_LSTAT, symbol, (uintptr_t)&second, 0) || (second.mode & 0170000) != 0120000 ||
        uos_nfd_open(loop, UOS_READ) != UOS_ELOOP || uos_remove(loop, 0)) {
        return 14;
    }
    char target[10];
    if (uos_vfs_control(UOS_VFS_READLINK, symbol, (uintptr_t)target, sizeof(target)) != 4 ||
        memcmp(target, "hard", 4)) {
        return 15;
    }
    int64_t fd = uos_open(alias, UOS_READ);
    if (fd < 0 || uos_replace(file, "busy", 4) >= 0 || uos_close((uint64_t)fd)) { return 16; }
    if (uos_vfs_control(UOS_VFS_CHMOD, alias, 0400, 0) || uos_nfd_open(file, UOS_WRITE) >= 0 ||
        uos_vfs_control(UOS_VFS_CHMOD, file, 0600, 0) || uos_replace(file, "after", 5) != 5 ||
        !read_prefix(alias, "after") || uos_remove(file, 0) || !read_prefix(symbol, "after")) {
        return 17;
    }
    uos_puts("PASS: link traversal, ELOOP, hard-link identity, permissions, leases and unlink.\n");
    return 0;
}
static int fat(void)
{
    const char *path = "/exchange/OurOS FAT32 sample.txt";
    if (uos_open("/boot/FSCHK-FORBIDDEN.TXT", UOS_WRITE | UOS_CREATE | UOS_EXCL) >= 0) { return 19; }
    int64_t fd = uos_open(path, UOS_READ | UOS_WRITE | UOS_CREATE | UOS_EXCL);
    if (fd < 0) { return 20; }
    if (uos_write_file((uint64_t)fd, "FAT write", 9) != 9 || uos_ftruncate((uint64_t)fd, 1030)) { return 21; }
    char buffer[8];
    if (uos_pread((uint64_t)fd, buffer, sizeof(buffer), 1022) != sizeof(buffer)) { return 22; }
    for (unsigned i = 0; i < sizeof(buffer); ++i) {
        if (buffer[i]) { return 22; }
    }
    if (uos_ftruncate((uint64_t)fd, 9) || uos_close((uint64_t)fd) || !read_prefix(path, "FAT write")) { return 23; }
    uos_puts("PASS: writable FAT32 LFN and descriptor truncation.\n");
    return 0;
}
static int framebuffer(void)
{
    int64_t fd = uos_nfd_open("/dev/fb0", UOS_READ | UOS_WRITE);
    if (fd < 0) { return 30; }
    struct uos_fb_mode mode;
    unsigned char old[4], readback[4], sample[] = {1, 2, 3, 4};
    if (uos_ioctl((unsigned)fd, UOS_IOCTL_FB_MODE, &mode, sizeof(mode)) || mode.width != 320 || mode.height != 192 ||
        mode.stride != 1288 || mode.bytes < (uint64_t)mode.stride * mode.height ||
        uos_nfd_read((unsigned)fd, old, sizeof(old)) != sizeof(old) || uos_nfd_seek((unsigned)fd, 0, 0) ||
        uos_nfd_write((unsigned)fd, sample, sizeof(sample)) != sizeof(sample) || uos_nfd_seek((unsigned)fd, 0, 0) ||
        uos_nfd_read((unsigned)fd, readback, sizeof(readback)) != sizeof(readback) ||
        memcmp(sample, readback, sizeof(sample)) || uos_nfd_seek((unsigned)fd, 0, 0) ||
        uos_nfd_write((unsigned)fd, old, sizeof(old)) != sizeof(old) || uos_nfd_close((unsigned)fd)) {
        return 31;
    }
    uos_puts("PASS: framebuffer device geometry, positioned pixel I/O and restore.\n");
    return 0;
}

static int watch_case(void)
{
    const char *directory = "/tmp/watchcheck", *first = "/tmp/watchcheck/one", *second = "/tmp/watchcheck/two";
    if (uos_mkdir(directory)) { return 40; }
    int64_t watch = uos_fs_watch(directory, UOS_FS_CREATE | UOS_FS_MODIFY | UOS_FS_RENAME | UOS_FS_DELETE);
    if (watch < 0) { return 41; }
    unsigned fd = (unsigned)watch;
    int64_t child = uos_fork();
    if (child < 0) { return 42; }
    if (!child) {
        (void)uos_sleep_ms(50);
        int64_t file = uos_nfd_open(first, UOS_WRITE | UOS_CREATE | UOS_EXCL);
        if (file < 0 || uos_nfd_write((unsigned)file, "one", 3) != 3 || uos_nfd_close((unsigned)file) ||
            uos_rename(first, second) || uos_remove(second, 0)) {
            return 43;
        }
        return 0;
    }
    unsigned expected[] = {UOS_FS_CREATE, UOS_FS_MODIFY, UOS_FS_RENAME, UOS_FS_DELETE};
    for (unsigned i = 0; i < 4; ++i) {
        struct uos_event ready = {.source = UOS_EVENT_FD, .events = UOS_EVENT_READ, .object = fd};
        struct uos_fs_event event;
        if (uos_event_wait(&ready, 1, 2000) != 1 || uos_nfd_read(fd, &event, sizeof(event)) != sizeof(event) ||
            event.kind != expected[i] || strcmp(event.path, i == 3 ? second : first) ||
            (i == 2 && strcmp(event.target, second))) {
            return 44;
        }
    }
    if (uos_wait((uint64_t)child) || uos_nfd_close(fd) || uos_remove(directory, 1)) { return 45; }
    uos_puts("PASS: VFS watch events woke a blocked EL0 descriptor reader in order.\n");
    return 0;
}

static int lock_case(void)
{
    const char *path = "/tmp/file-lock";
    int64_t open = uos_nfd_open(path, UOS_WRITE | UOS_CREATE | UOS_EXCL);
    if (open < 0) { return 50; }
    unsigned fd = (unsigned)open;
    struct uos_file_lock a = {.length = 8, .mode = UOS_LOCK_EXCLUSIVE};
    struct uos_file_lock b = {.first = 8, .length = 8, .mode = UOS_LOCK_EXCLUSIVE};
    uint64_t parent = (uint64_t)uos_getpid();
    if (uos_nfd_lock(fd, &a)) { return 51; }
    int64_t child = uos_fork();
    if (child < 0) { return 52; }
    if (!child) {
        struct uos_message ready = {.peer = parent, .bytes = 1, .data = {'R'}};
        if (uos_nfd_lock(fd, &a) != UOS_EAGAIN || uos_nfd_lock(fd, &b) || uos_ipc_send(&ready, 1000) < 0) { return 53; }
        (void)uos_sleep_ms(120);
        a.timeout_ms = 2000;
        if (uos_nfd_lock(fd, &a) != UOS_EDEADLK || uos_nfd_close(fd)) { return 54; }
        return 0;
    }
    struct uos_message ready;
    if (uos_ipc_recv((uint64_t)child, &ready, 2000) < 0 || ready.data[0] != 'R') { return 55; }
    b.timeout_ms = 3000;
    if (uos_nfd_lock(fd, &b) || uos_wait((uint64_t)child) || uos_nfd_close(fd) || uos_remove(path, 0)) { return 56; }
    uos_puts("PASS: inherited descriptors, byte-range waits, cycle rejection and close release.\n");
    return 0;
}

static int64_t read_file(unsigned fd, unsigned char data[1024])
{
    int64_t first = uos_nfd_read(fd, data, 512);
    if (first < 0 || first < 512) { return first; }
    int64_t second = uos_nfd_read(fd, data + 512, 512);
    return second < 0 ? second : first + second;
}
static int overlay_case(void)
{
    const char *upper = "/overlay/HELLO.ELF", *lower = "/boot/HELLO.ELF";
    unsigned char previous[1024], current[1024];
    int64_t fd = uos_nfd_open(upper, UOS_READ);
    if (fd < 0) { return 60; }
    int64_t bytes = read_file((unsigned)fd, previous);
    if (bytes <= 0 || bytes >= (int64_t)sizeof(previous) || uos_nfd_close((unsigned)fd)) { return 61; }
    fd = uos_nfd_open("/overlay/hello.elf", UOS_READ | UOS_WRITE | UOS_APPEND);
    if (fd < 0 || uos_nfd_write((unsigned)fd, "!", 1) != 1 || uos_nfd_seek((unsigned)fd, 0, 0) ||
        read_file((unsigned)fd, current) != bytes + 1 || memcmp(previous, current, (size_t)bytes) ||
        current[bytes] != '!' || uos_nfd_close((unsigned)fd)) {
        return 62;
    }
    if (uos_rename(upper, "/overlay/renamed") || uos_nfd_open("/overlay/hello.elf", UOS_READ) != UOS_ENOENT ||
        uos_remove("/overlay/renamed", 0)) {
        return 63;
    }
    fd = uos_nfd_open(lower, UOS_READ);
    if (fd < 0 || read_file((unsigned)fd, current) != bytes || memcmp(previous, current, (size_t)bytes) ||
        uos_nfd_close((unsigned)fd)) {
        return 64;
    }
    uos_puts("PASS: overlay copy-up, rename whiteout and unchanged boot bytes.\n");
    return 0;
}

static int reflink_case(bool reopen)
{
    const char *source = "/data/clone-source", *clone = "/data/clone-copy";
    if (reopen) {
        if (!read_prefix(source, "original") || !read_prefix(clone, "changed")) { return 70; }
        uos_puts("PASS: independent clone data survived remount.\n");
        return 0;
    }
    struct uos_file_metadata a, b;
    if (uos_replace(source, "original", 8) != 8 || uos_reflink(source, clone) ||
        uos_vfs_control(UOS_VFS_STAT, source, (uintptr_t)&a, 0) ||
        uos_vfs_control(UOS_VFS_STAT, clone, (uintptr_t)&b, 0) || !a.inode || a.inode == b.inode || a.links != 1 ||
        b.links != 1 || !read_prefix(clone, "original") || uos_replace(clone, "changed", 7) != 7 ||
        !read_prefix(source, "original")) {
        return 71;
    }
    uos_puts("PASS: reflink created a distinct inode and copy-on-write preserved the source.\n");
    return 0;
}

static int fuse_case(void)
{
    int64_t fd = uos_nfd_open("/mnt/fuse/write", UOS_READ | UOS_WRITE);
    if (fd < 0) { return 80; }
    unsigned char data[5];
    if (uos_nfd_read((unsigned)fd, data, 5) != 5 || memcmp(data, "seed\n", 5) ||
        uos_nfd_seek((unsigned)fd, 0, UOS_SEEK_SET) || uos_nfd_write((unsigned)fd, "live\n", 5) != 5 ||
        uos_nfd_seek((unsigned)fd, 0, UOS_SEEK_SET) || uos_nfd_read((unsigned)fd, data, 5) != 5 ||
        memcmp(data, "live\n", 5) || uos_nfd_close((unsigned)fd)) {
        return 81;
    }
    uos_puts("PASS: FUSE read and write\n");
    return 0;
}

enum { WORKERS = 2, WORK_ROUNDS = 4, WORK_PAGE = 4096, WORK_BYTES = 2 * WORK_PAGE };

static int workload_writer(unsigned worker, unsigned first)
{
    char stage[40], published[40];
    (void)snprintf(stage, sizeof(stage), "/data/v7-work/.stage%u", worker);
    (void)snprintf(published, sizeof(published), "/data/v7-work/result%u", worker);
    unsigned char block[512];
    for (unsigned generation = first; generation < first + WORK_ROUNDS; ++generation) {
        int64_t fd = uos_nfd_open(stage, UOS_READ | UOS_WRITE | UOS_CREATE | UOS_TRUNC);
        if (fd < 0) { return 91; }
        for (unsigned offset = 0; offset < WORK_BYTES; offset += sizeof(block)) {
            for (unsigned i = 0; i < sizeof(block); ++i) {
                block[i] = (unsigned char)(worker * 97 + generation * 29 + (offset + i) * 13);
            }
            if (uos_nfd_write((unsigned)fd, block, sizeof(block)) != sizeof(block)) { return 92; }
            (void)uos_yield();
        }
        int64_t address = uos_mmap_fd(0, WORK_BYTES, UOS_READ | UOS_WRITE, UOS_MAP_SHARED, (unsigned)fd, 0);
        if (address <= 0) { return 93; }
        unsigned char *mapped = (void *)(uintptr_t)address;
        for (unsigned i = WORK_PAGE; i < WORK_BYTES; ++i) { mapped[i] ^= 0x5a; }
        if (uos_msync(mapped, WORK_BYTES) || uos_munmap(mapped, WORK_BYTES)) { return 94; }
        if (uos_call4(UOS_SYS_NUMBERED_FD, UOS_NFD_SYNC, (unsigned)fd, 0, 0) || uos_nfd_close((unsigned)fd)) {
            return 100;
        }
        printf("v7 publish worker=%u generation=%u\n", worker, generation);
        (void)uos_yield();
        if (uos_publish(stage, published) || uos_sync()) { return 95; }
        printf("v7 durable worker=%u generation=%u\n", worker, generation);
        (void)uos_sleep_ms(25);
    }
    return 0;
}

static int workload(unsigned first)
{
    uint64_t children[WORKERS];
    for (unsigned i = 0; i < WORKERS; ++i) {
        char command[96];
        struct app_args args;
        (void)snprintf(command, sizeof(command), "/boot/FSCHK.ELF v7-writer %u %u", i, first);
        if (!app_args_parse(command, &args)) { return 97; }
        int64_t pid = uos_spawn_ex(&args, 25, NULL, UOS_SPAWN_INHERIT_STREAMS);
        if (pid <= 0) { return 98; }
        children[i] = (uint64_t)pid;
    }
    for (unsigned i = 0; i < WORKERS; ++i) {
        int64_t code = uos_wait(children[i]);
        if (code) {
            printf("v7 workload worker=%u exit=%lld\n", i, (long long)code);
            return 99;
        }
    }
    return 0;
}

static int v7_large(void)
{
    enum { SIZE = 16 * 1024 * 1024 };
    int64_t fd = uos_open("/data/large", UOS_READ | UOS_WRITE | UOS_CREATE | UOS_TRUNC);
    if (fd < 0 || uos_pwrite(fd, "start", 5, 0) != 5 || uos_pwrite(fd, "middle", 6, SIZE / 2 + 7) != 6 ||
        uos_pwrite(fd, "trim", 4, SIZE - 8) != 4) {
        return 119;
    }
    if (uos_ftruncate(fd, SIZE - 7) || uos_ftruncate(fd, SIZE) || uos_pwrite(fd, "end", 3, SIZE - 3) != 3) {
        return 120;
    }
    char tail[8] = {0};
    if (uos_pread(fd, tail, sizeof(tail), SIZE - sizeof(tail)) != sizeof(tail) ||
        memcmp(tail, "t\0\0\0\0end", sizeof(tail)) || uos_close(fd) || uos_sync()) {
        return 121;
    }
    uos_puts("PASS: v7 sparse 16 MiB file and truncated tail\n");
    return 0;
}

static int v7_create_many(void)
{
    if (uos_mkdir("/data/many")) { return 1; }
    char path[32];
    for (unsigned i = 0; i < 10000; ++i) {
        (void)snprintf(path, sizeof(path), "/data/many/n%05u", i);
        int64_t fd = uos_open(path, UOS_WRITE | UOS_CREATE | UOS_EXCL);
        if (fd < 0 || uos_close((uint64_t)fd)) {
            printf("FAIL: create file %u\n", i);
            return 2;
        }
    }
    if (uos_sync()) { return 3; }
    uos_puts("PASS: created 10,000 indexed files in OurFS.\n");
    return 0;
}

static int v7_quota_worker(void)
{
    if (uos_argc() != 2) { return 2; }
    struct uos_credentials info;
    if (uos_call2(UOS_SYS_CREDENTIALS, UOS_CREDENTIAL_INFO, (uintptr_t)&info) ||
        (info.uid != 1001 && info.uid != 1002) || info.gid != info.uid + 1000) {
        return 3;
    }
    unsigned blocks = info.uid - 1000;
    const char *path = blocks == 1 ? "/data/user1/file" : "/data/user2/file";
    const char *sibling = blocks == 1 ? "/data/user2/denied" : "/data/user1/denied";
    if (uos_sleep_ms(1000) || uos_sleep_ms(1000)) { return 4; }
    char *buffer = malloc(4096);
    if (!buffer) { return 5; }
    memset(buffer, 'q', 4096);
    int64_t fd = uos_open(path, UOS_WRITE | UOS_CREATE | UOS_APPEND);
    bool ok = fd >= 0;
    for (unsigned n = 0; ok && n < blocks; ++n) {
        ok = uos_write_file((uint64_t)fd, buffer, 4096) == 4096 && !uos_sleep_ms(100);
    }
    if (fd >= 0) {
        bool denied = uos_write_file((uint64_t)fd, buffer, 1) == UOS_ENOSPC;
        ok = uos_close((uint64_t)fd) == 0 && denied && ok;
    }
    free(buffer);
    ok = ok && uos_replace(sibling, "x", 1) < 0 && !uos_sync();
    if (ok) { uos_puts(blocks == 1 ? "PASS: quota worker one\n" : "PASS: quota worker two\n"); }
    return ok ? 0 : 6;
}

static int v7_stream(void)
{
    const uint64_t length = 128u * 1024u * 1024u;
    int64_t mapping = uos_mmap(NULL, UOS_V7_STREAM_BYTES, UOS_READ | UOS_WRITE, UOS_MAP_PRIVATE | UOS_MAP_ANON, 0, 0);
    if (mapping <= 0) {
        printf("v7 stream: transfer buffer mmap returned %lld\n", (long long)mapping);
        return 122;
    }
    unsigned char *buffer = (void *)(uintptr_t)mapping;
    int64_t fd = uos_open("/data/stream", UOS_READ | UOS_WRITE | UOS_CREATE | UOS_TRUNC);
    if (fd < 0) {
        printf("v7 stream: open /data/stream returned %lld\n", (long long)fd);
        (void)uos_munmap(buffer, UOS_V7_STREAM_BYTES);
        return 122;
    }
    bool ok = true;
    for (unsigned i = 0; i < 32 && ok; ++i) {
        memset(buffer, (int)(i + 1), UOS_V7_STREAM_BYTES);
        ok = uos_pwrite((uint64_t)fd, buffer, UOS_V7_STREAM_BYTES, (uint64_t)i * UOS_V7_STREAM_BYTES) ==
            UOS_V7_STREAM_BYTES;
    }
    if (uos_munmap(buffer, UOS_V7_STREAM_BYTES)) { ok = false; }
    char tail[4];
    ok = ok && uos_pwrite((uint64_t)fd, "tail", 4, length - 4) == 4 && !uos_ftruncate((uint64_t)fd, length - 2) &&
        !uos_ftruncate((uint64_t)fd, length) &&
        uos_pread((uint64_t)fd, tail, sizeof(tail), length - 4) == sizeof(tail) && !memcmp(tail, "ta\0\0", 4);
    if (uos_close((uint64_t)fd) || !ok || uos_sync()) { return 123; }
    uos_puts("PASS: bounded writes and a 128 MiB sparse file\n");
    return 0;
}

/* Task 570: identical timed workload before and after a transport change. */
static int v7_queue_bench(void)
{
    enum { PAGE_BYTES = 4096, PAGES = 1024, RANDOM_PAGES = 64, RUN_PAGES = UOS_V7_STREAM_BYTES / PAGE_BYTES };
    int64_t mapping = uos_mmap(NULL, UOS_V7_STREAM_BYTES, UOS_READ | UOS_WRITE, UOS_MAP_PRIVATE | UOS_MAP_ANON, 0, 0);
    if (mapping <= 0) { return 1; }
    unsigned char *buffer = (void *)(uintptr_t)mapping;
    int64_t fd = uos_open("/data/queue-bench", UOS_READ | UOS_WRITE | UOS_CREATE | UOS_TRUNC);
    if (fd < 0) {
        (void)uos_munmap(buffer, UOS_V7_STREAM_BYTES);
        return 2;
    }
    int result = 3;
    uint64_t start = (uint64_t)uos_time_us();
    for (unsigned page = 0; page < PAGES; page += RUN_PAGES) {
        for (unsigned i = 0; i < RUN_PAGES; ++i) { memset(buffer + i * PAGE_BYTES, (page + i) % 251, PAGE_BYTES); }
        if (uos_pwrite(fd, buffer, UOS_V7_STREAM_BYTES, (uint64_t)page * PAGE_BYTES) != UOS_V7_STREAM_BYTES) {
            goto done;
        }
    }
    if (uos_sync()) { goto done; }
    uint64_t sequential_write = (uint64_t)uos_time_us() - start;
    start = (uint64_t)uos_time_us();
    for (unsigned page = 0; page < PAGES; ++page) {
        for (unsigned sector = 0; sector < PAGE_BYTES; sector += 512) {
            if (uos_pread(fd, buffer + sector, 512, (uint64_t)page * PAGE_BYTES + sector) != 512) { goto done; }
        }
        for (unsigned i = 0; i < PAGE_BYTES; ++i) {
            if (buffer[i] != page % 251) { goto done; }
        }
    }
    uint64_t sequential_read = (uint64_t)uos_time_us() - start;
    start = (uint64_t)uos_time_us();
    for (unsigned i = 0; i < RANDOM_PAGES; ++i) {
        unsigned page = (i * 73 + 19) % PAGES;
        memset(buffer, 255 - i, PAGE_BYTES);
        if (uos_pwrite(fd, buffer, PAGE_BYTES, (uint64_t)page * PAGE_BYTES) != PAGE_BYTES) { goto done; }
    }
    if (uos_sync()) { goto done; }
    uint64_t random_write = (uint64_t)uos_time_us() - start;
    start = (uint64_t)uos_time_us();
    for (unsigned i = 0; i < RANDOM_PAGES; ++i) {
        unsigned page = (i * 73 + 19) % PAGES;
        for (unsigned sector = 0; sector < PAGE_BYTES; sector += 512) {
            if (uos_pread(fd, buffer + sector, 512, (uint64_t)page * PAGE_BYTES + sector) != 512) { goto done; }
        }
        for (unsigned j = 0; j < PAGE_BYTES; ++j) {
            if (buffer[j] != 255 - i) { goto done; }
        }
    }
    printf(
        "Block file bench seq_write_us=%llu seq_read_us=%llu random_write_us=%llu random_read_us=%llu\n",
        (unsigned long long)sequential_write, (unsigned long long)sequential_read, (unsigned long long)random_write,
        (unsigned long long)((uint64_t)uos_time_us() - start));
    result = 0;
done:
    if (uos_close(fd)) { result = 4; }
    if (uos_munmap(buffer, UOS_V7_STREAM_BYTES)) { result = 4; }
    return result;
}

static int v7_mapping(const char *mode)
{
    const char *path = "/data/mapped";
    bool full = !strcmp(mode, "v7-map-full");
    int64_t writer = uos_open(path, UOS_READ | UOS_WRITE | UOS_CREATE | UOS_TRUNC);
    if (writer < 0 || uos_ftruncate(writer, WORK_PAGE) || uos_pwrite(writer, "initial", 7, 0) != 7) { return 101; }
    int64_t address = uos_mmap(NULL, WORK_PAGE, UOS_READ | UOS_WRITE, UOS_MAP_SHARED, writer, 0);
    if (address <= 0) { return 102; }
    char *mapped = (void *)(uintptr_t)address;
    if (memcmp(mapped, "initial", 7)) { return 103; }
    memcpy(mapped, "mapped!", 7);
    /* The child opens its own description and demand-faults an independent alias. */
    int64_t pid = uos_fork();
    if (pid < 0) { return 104; }
    if (!pid) {
        char sample[7];
        int64_t reader = uos_nfd_open(path, UOS_READ);
        if (reader < 0 || uos_nfd_read(reader, sample, sizeof(sample)) != sizeof(sample) ||
            memcmp(sample, "mapped!", 7)) {
            return 105;
        }
        int64_t alias = uos_mmap_fd(NULL, WORK_PAGE, UOS_READ, UOS_MAP_SHARED, reader, 0);
        if (alias <= 0 || memcmp((void *)(uintptr_t)alias, "mapped!", 7)) { return 106; }
        if (uos_pwrite(writer, "buffer!", 7, 0) != 7 || memcmp((void *)(uintptr_t)alias, "buffer!", 7)) { return 107; }
        if (uos_munmap((void *)(uintptr_t)alias, WORK_PAGE) || uos_nfd_close(reader)) { return 108; }
        return 0;
    }
    int64_t status = uos_wait(pid);
    if (status || memcmp(mapped, "buffer!", 7)) {
        printf("v7 mapping child=%lld\n", (long long)status);
        return 109;
    }
    if (full) {
        int64_t fill = uos_open("/data/filler", UOS_WRITE | UOS_CREATE | UOS_TRUNC);
        if (fill < 0) { return 110; }
        unsigned offset = 0;
        do {
            status = uos_pwrite(fill, "x", 1, offset);
            offset += WORK_PAGE;
        } while (status == 1 && offset < 1024 * WORK_PAGE);
        if (status != UOS_ENOSPC || uos_close(fill)) { return 111; }
        /* An indexed append can fail while a one-leaf allocation still fits. */
        for (unsigned i = 0; i < 3; ++i) {
            char name[32];
            snprintf(name, sizeof(name), "/data/fill%u", i);
            fill = uos_open(name, UOS_WRITE | UOS_CREATE | UOS_TRUNC);
            if (fill < 0) { return 112; }
            status = uos_pwrite(fill, "x", 1, 0);
            if (uos_close(fill)) { return 113; }
            if (status == UOS_ENOSPC) { break; }
            if (status != 1) { return 114; }
        }
    }
    memcpy(mapped, "durable", 7);
    int64_t reader = uos_nfd_open(path, UOS_READ);
    if (reader < 0) { return 115; }
    if (!strcmp(mode, "v7-map-fsync") || full) {
        status = uos_call4(UOS_SYS_NUMBERED_FD, UOS_NFD_SYNC, reader, 0, 0);
        if (status != (full ? UOS_ENOSPC : 0)) { return 116; }
    }
    if (strcmp(mode, "v7-map-fsync")) {
        status = uos_msync(mapped, WORK_PAGE);
        if (status != (full ? UOS_ENOSPC : 0)) { return 117; }
    }
    if (uos_nfd_close(reader)) { return 118; }
    uos_puts(full ? "PASS: v7 fsync and msync report ENOSPC\n" : "PASS: v7 mapped update durable\n");
    /* The harness stops QEMU here to exclude unmap and process-exit writeback. */
    if (!full) { (void)uos_sleep_ms(3000); }
    return 0;
}

static int v7_mapping_fault(bool file_sync)
{
    const struct uos_cgroup_limits limits = {.pages = 1024, .quota_us = 100000, .period_us = 100000};
    if (uos_cgroup_create(&limits)) { return 121; }
    int64_t fd = uos_nfd_open("/data/mapped", UOS_READ | UOS_WRITE);
    if (fd < 0) { return 122; }
    int64_t address = uos_mmap_fd(NULL, WORK_PAGE, UOS_READ | UOS_WRITE, UOS_MAP_SHARED, fd, 0);
    if (address <= 0) { return 123; }
    char *mapped = (void *)(uintptr_t)address;
    if (memcmp(mapped, "buffer!", 7)) { return 124; }
    int64_t alias = uos_nfd_open("/data/mapped", UOS_READ);
    if (alias < 0) { return 126; }
    memcpy(mapped, "durable", 7);
    int64_t status = file_sync ? uos_call4(UOS_SYS_NUMBERED_FD, UOS_NFD_SYNC, fd, 0, 0) : uos_msync(mapped, WORK_PAGE);
    if (status != UOS_ERROR) { return 125; }
    if (uos_call4(UOS_SYS_NUMBERED_FD, UOS_NFD_SYNC, alias, 0, 0) != UOS_ERROR ||
        uos_msync(mapped, WORK_PAGE) != UOS_ERROR || uos_nfd_close(alias)) {
        return 126;
    }
    struct uos_cgroup_writeback_info queue;
    if (uos_cgroup_writeback_info(&queue) || queue.queued || queue.completed || queue.cancelled ||
        queue.failed != (file_sync ? 2u : 1u)) {
        return 127;
    }
    uos_puts("PASS: v7 block write error reached caller\n");
    (void)uos_sleep_ms(3000);
    return 0;
}

static int v7_lifetime(bool cut)
{
    const char *path = "/data/lifetime", *next = "/data/renamed", *replacement = "/data/alternate";
    int64_t fd = uos_open(path, UOS_READ | UOS_WRITE | UOS_CREATE | UOS_TRUNC);
    if (fd < 0 || uos_ftruncate(fd, 2 * WORK_PAGE) || uos_pwrite(fd, "old", 3, 0) != 3 ||
        uos_pwrite(fd, "tail", 4, WORK_PAGE) != 4) {
        return 131;
    }
    int64_t address = uos_mmap(NULL, 2 * WORK_PAGE, UOS_READ | UOS_WRITE, UOS_MAP_SHARED, fd, 0);
    if (address <= 0) { return 132; }
    volatile char *mapped = (void *)(uintptr_t)address;
    if (mapped[0] != 'o' || mapped[WORK_PAGE] != 't' || uos_rename(path, next) ||
        uos_replace(replacement, "new", 3) != 3 || uos_publish(replacement, next)) {
        return 133;
    }
    char data[8];
    int64_t newfd = uos_open(next, UOS_READ);
    if (newfd < 0 || uos_read(newfd, data, 3) != 3 || memcmp(data, "new", 3) || uos_pread(fd, data, 3, 0) != 3 ||
        memcmp(data, "old", 3) || mapped[0] != 'o') {
        return 134;
    }
    if (uos_remove(next, 0) || uos_replace(next, "third", 5) != 5 || uos_pread(newfd, data, 3, 0) != 3 ||
        memcmp(data, "new", 3) || uos_close(newfd)) {
        return 135;
    }
    if (cut) {
        uos_puts("PASS: v7 detached inode held open across the cut fixture.\n");
        (void)uos_sleep_ms(10000);
        return 0;
    }
    if (uos_ftruncate(fd, 2) || uos_ftruncate(fd, 2 * WORK_PAGE) || mapped[0] != 'o' || mapped[1] != 'l' || mapped[2] ||
        mapped[WORK_PAGE]) {
        return 136;
    }
    mapped[WORK_PAGE] = 'x';
    if (uos_msync((void *)(uintptr_t)address, 2 * WORK_PAGE) || uos_pread(fd, data, 1, WORK_PAGE) != 1 ||
        data[0] != 'x' || uos_munmap((void *)(uintptr_t)address, 2 * WORK_PAGE) || uos_close(fd)) {
        return 137;
    }
    uos_puts("PASS: v7 inode identity, rename replacement, open unlink and mapped truncate.\n");
    return 0;
}

static int v7_append(void)
{
    const char *path = "/data/append-race";
    if (uos_replace(path, "", 0) != 0) { return 140; }
    int64_t child = uos_fork();
    if (child < 0) { return 141; }
    int64_t fd = uos_open(path, UOS_WRITE | UOS_APPEND);
    const char *record = child ? "aaaa" : "bbbb";
    if (fd < 0) { return 142; }
    for (unsigned i = 0; i < 32; ++i) {
        if (uos_write_file(fd, record, 4) != 4) { return 143; }
        (void)uos_yield();
    }
    if (uos_close(fd)) { return 144; }
    if (!child) { return 0; }
    if (uos_wait(child)) { return 145; }
    char bytes[256];
    fd = uos_open(path, UOS_READ);
    if (fd < 0 || uos_read(fd, bytes, sizeof(bytes)) != sizeof(bytes) || uos_read(fd, bytes, 1) != 0 || uos_close(fd)) {
        return 146;
    }
    unsigned first = 0, second = 0;
    for (unsigned i = 0; i < sizeof(bytes); i += 4) {
        if (!memcmp(bytes + i, "aaaa", 4)) {
            ++first;
        } else if (!memcmp(bytes + i, "bbbb", 4)) {
            ++second;
        } else {
            return 147;
        }
    }
    if (first != 32 || second != 32) { return 148; }
    uos_puts("PASS: v7 independent append descriptors published complete records.\n");
    return 0;
}

static int descriptor_scale(void)
{
    const char *path = "/tmp/fdscale";
    int64_t seed = uos_nfd_open(path, UOS_WRITE | UOS_CREATE | UOS_TRUNC);
    if (seed < 0 || uos_nfd_close((unsigned)seed)) { return 1; }
    unsigned descriptors[64];
    for (unsigned i = 0; i < 64; ++i) {
        int64_t fd = uos_nfd_open(path, UOS_READ);
        if (fd < 0) { return 2; }
        descriptors[i] = (unsigned)fd;
        struct uos_file_lock lock = {.first = 2 * i, .length = 1, .mode = UOS_LOCK_SHARED};
        if (uos_nfd_lock(descriptors[i], &lock)) { return 3; }
    }
    for (unsigned i = 64; i > 0; --i) {
        if (uos_nfd_close(descriptors[i - 1])) { return 4; }
    }
    if (uos_remove(path, 0)) { return 5; }
    uos_puts("PASS: 64 concurrent EL0 file descriptors and record locks.\n");
    return 0;
}

static int name_race_worker(unsigned cpu, bool persistent)
{
    char first[64], second[64];
    const char *root = persistent ? "/data" : "/tmp";
    snprintf(first, sizeof(first), "%s/name-race-%u-a", root, cpu);
    snprintf(second, sizeof(second), "%s/name-race-%u-b", root, cpu);
    if (uos_sched_control(UOS_SCHED_AFFINITY, 0, 1u << cpu)) { return 1; }
    unsigned rounds = persistent ? 24 : 256;
    for (unsigned i = 0; i < rounds; ++i) {
        struct uos_entry entry;
        if (uos_stat(first, &entry) >= 0 || uos_stat(second, &entry) >= 0 ||
            uos_replace(first, "name-cache", 10) != 10 || uos_stat(first, &entry) || entry.bytes != 10 ||
            uos_rename(first, second) || uos_stat(first, &entry) >= 0 || uos_stat(second, &entry) ||
            entry.bytes != 10 || !read_prefix(second, "name-cache") || uos_remove(second, 0) ||
            uos_stat(second, &entry) >= 0) {
            printf("FAIL: name race CPU %u round %u\n", cpu, i);
            return 2;
        }
        (void)uos_yield();
    }
    struct uos_cpu_schedule schedule;
    if (uos_sched_control(UOS_SCHED_CPU_GET, 0, (uintptr_t)&schedule) || schedule.cpu != cpu) { return 3; }
    printf("PASS: name race CPU %u rounds %u\n", cpu, rounds);
    return 0;
}

static int name_race(bool persistent)
{
    int64_t children[3];
    unsigned count = 0;
    for (unsigned cpu = 1; cpu <= 3; ++cpu) {
        int64_t child = uos_fork();
        if (!child) { return name_race_worker(cpu, persistent); }
        if (child < 0) { break; }
        children[count++] = child;
    }
    int status = count == 3 ? name_race_worker(0, persistent) : 4;
    for (unsigned i = 0; i < count; ++i) {
        if (uos_wait(children[i])) { status = 5; }
    }
    if (!status) { uos_puts("PASS: four-CPU name cache rename/unlink stress.\n"); }
    return status;
}

int app_main(void)
{
    char mode[24];
    if (uos_argc() > 2 && uos_arg(1, mode, sizeof(mode)) > 0) {
        char first[16], worker[8];
        unsigned generation, slot;
        if (!strcmp(mode, "v7-work") && uos_argc() == 3 && uos_arg(2, first, sizeof(first)) > 0 &&
            app_args_uint(first, 1000, &generation) && generation) {
            return workload(generation);
        }
        if (!strcmp(mode, "v7-writer") && uos_argc() == 4 && uos_arg(2, worker, sizeof(worker)) > 0 &&
            uos_arg(3, first, sizeof(first)) > 0 && app_args_uint(first, 1000, &generation) && generation &&
            app_args_uint(worker, WORKERS - 1, &slot)) {
            return workload_writer(slot, generation);
        }
        return 2;
    }
    if (uos_argc() != 2 || uos_arg(1, mode, sizeof(mode)) <= 0) { return 2; }
    if (!strcmp(mode, "v7-large")) { return v7_large(); }
    if (!strcmp(mode, "v7-stream")) { return v7_stream(); }
    if (!strcmp(mode, "v7-queue")) { return v7_queue_bench(); }
    if (!strcmp(mode, "v7-many")) { return v7_create_many(); }
    if (!strcmp(mode, "v7-quota")) { return v7_quota_worker(); }
    if (!strcmp(mode, "v7-lifetime")) { return v7_lifetime(false); }
    if (!strcmp(mode, "v7-orphan-cut")) { return v7_lifetime(true); }
    if (!strcmp(mode, "v7-append")) { return v7_append(); }
    if (!strcmp(mode, "v7-fsync-io")) { return v7_mapping_fault(true); }
    if (!strcmp(mode, "v7-msync-io")) { return v7_mapping_fault(false); }
    if (!strcmp(mode, "v7-map-fsync") || !strcmp(mode, "v7-map-msync") || !strcmp(mode, "v7-map-full")) {
        return v7_mapping(mode);
    }
    if (!strcmp(mode, "fuse")) { return fuse_case(); }
    if (!strcmp(mode, "fat")) { return fat(); }
    if (!strcmp(mode, "ram")) { return links("/tmp/linkcheck", false); }
    if (!strcmp(mode, "data")) { return links("/data/linkcheck", false); }
    if (!strcmp(mode, "data-reopen")) { return links("/data/linkcheck", true); }
    if (!strcmp(mode, "fb")) { return framebuffer(); }
    if (!strcmp(mode, "watch")) { return watch_case(); }
    if (!strcmp(mode, "fd-scale")) { return descriptor_scale(); }
    if (!strcmp(mode, "name-race")) { return name_race(false); }
    if (!strcmp(mode, "v7-name-race")) { return name_race(true); }
    if (!strcmp(mode, "lock")) { return lock_case(); }
    if (!strcmp(mode, "overlay")) { return overlay_case(); }
    if (!strcmp(mode, "reflink")) { return reflink_case(false); }
    if (!strcmp(mode, "reflink-reopen")) { return reflink_case(true); }
    return namespace_check(!strcmp(mode, "virtio"));
}
