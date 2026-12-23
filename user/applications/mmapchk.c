#include "text_io.h"

enum { PAGE = 4096, MIB = 1024 * 1024, RW = UOS_READ | UOS_WRITE, ANON = UOS_MAP_ANON | UOS_MAP_PRIVATE };
static const char path[] = "/tmp/mmap-check";
static const char exec_path[] = "/tmp/mmap-exec";
static int failure(unsigned line)
{
    char digits[12];
    unsigned end = sizeof(digits) - 1;
    digits[end] = 0;
    do {
        digits[--end] = (char)('0' + line % 10);
        line /= 10;
    } while (line);
    uos_puts("FAIL: MMAPCHK line ");
    uos_puts(digits + end);
    uos_puts("\n");
    return 1;
}
#define CHECK(test) \
    do { \
        if (!(test)) { return failure(__LINE__); } \
    } while (0)

static int sparse(void)
{
    int64_t result = uos_mmap(0, 64 * MIB, RW, ANON, 0, 0);
    CHECK(result > 0);
    volatile unsigned char *p = (void *)(uintptr_t)result;
    CHECK(uos_mmap((void *)(p + PAGE), PAGE, UOS_READ, ANON, 0, 0) == UOS_EEXIST);
    CHECK(uos_mprotect((void *)(p + 1), PAGE, UOS_READ) == UOS_ERROR);
    for (unsigned i = 0; i < 1280; ++i) {
        unsigned where = (i / 40) * 2 * MIB + (i % 40) * PAGE;
        CHECK(p[where] == 0);
        p[where] = (unsigned char)i;
    }
    for (unsigned i = 0; i < 1280; ++i) { CHECK(p[(i / 40) * 2 * MIB + (i % 40) * PAGE] == (unsigned char)i); }
    CHECK(!uos_mprotect((void *)(p + 2 * PAGE), PAGE, 0));
    CHECK(uos_getcwd((char *)(p + 2 * PAGE), 16) == UOS_EFAULT);
    CHECK(!uos_mprotect((void *)(p + 2 * PAGE), PAGE, UOS_READ) && p[2 * PAGE] == 2);
    CHECK(uos_getcwd((char *)(p + 2 * PAGE), 16) == UOS_EFAULT);
    CHECK(!uos_mprotect((void *)(p + 2 * PAGE), PAGE, RW));
    CHECK(uos_getcwd((char *)(p + 3 * PAGE - 1), 16) > 0 && p[3 * PAGE - 1] == '/');
    int64_t legacy = uos_alloc_pages(1);
    CHECK(legacy > 0 && p[62 * MIB + 39 * PAGE] == (unsigned char)1279 && !uos_free_pages((void *)(uintptr_t)legacy));
    CHECK(!uos_munmap((void *)(p + 2 * PAGE), PAGE));
    CHECK(uos_mprotect((void *)p, 4 * PAGE, UOS_READ) == UOS_ENOENT);
    CHECK(uos_mmap((void *)(p + 2 * PAGE), PAGE, RW, ANON, 0, 0) == result + 2 * PAGE && p[2 * PAGE] == 0);
    CHECK(!uos_munmap((void *)p, 64 * MIB));
    CHECK(uos_getcwd((char *)p, 16) == UOS_EFAULT);
    uos_puts("PASS: sparse arena, 1280 resident pages, permissions, partial unmap and exact reuse.\n");
    return 0;
}

static int files(void)
{
    int64_t h = uos_open(path, RW | UOS_CREATE | UOS_TRUNC);
    CHECK(h > 0 && uos_write_file((uint64_t)h, "original", 8) == 8);
    int64_t a = uos_mmap(0, 8, RW, UOS_MAP_SHARED, (uint64_t)h, 0);
    int64_t b = uos_mmap(0, 8, UOS_READ, UOS_MAP_SHARED, (uint64_t)h, 0);
    int64_t c = uos_mmap(0, 8, RW, UOS_MAP_PRIVATE, (uint64_t)h, 0);
    CHECK(a > 0 && b > 0 && c > 0 && a != b && b != c);
    CHECK(uos_pwrite((uint64_t)h, "z", 1, 8) == UOS_EBUSY && uos_ftruncate((uint64_t)h, 4) == UOS_EBUSY);
    volatile char *shared = (void *)(uintptr_t)a;
    volatile char *alias = (void *)(uintptr_t)b;
    volatile char *private = (void *)(uintptr_t)c;
    CHECK(shared[0] == 'o' && alias[0] == 'o' && private[0] == 'o' && !shared[8]);
  private
    [0] = 'P';
    shared[0] = 'S';
    CHECK(alias[0] == 'S' && private[0] == 'P');
    char byte;
    CHECK(uos_pread((uint64_t)h, &byte, 1, 0) == 1 && byte == 'S');
    CHECK(uos_pwrite((uint64_t)h, "Z", 1, 1) == 1 && alias[1] == 'Z' && private[1] == 'r');
    CHECK(!uos_sync());
    CHECK(!uos_msync((void *)c, 8) && !uos_msync((void *)a, 8));
    CHECK(uos_pread((uint64_t)h, &byte, 1, 0) == 1 && byte == 'S' && uos_seek((uint64_t)h, 0, UOS_SEEK_CUR) == 8);
    int64_t pid = uos_fork();
    CHECK(pid >= 0);
    if (!pid) {
      private
        [0] = 'C';
        shared[1] = 'H';
        return (private[0] == 'C' && alias[1] == 'H') ? 0 : 1;
    }
    CHECK(!uos_wait((uint64_t)pid) && private[0] == 'P' && shared[1] == 'H');
    struct uos_ioring ring;
    char ring_read = 0, ring_write = 'Q';
    CHECK(uos_ioring_setup(&ring) == UOS_IORING_ENTRIES);
    ring.submission[0] = (struct uos_io_submission){
        .operation = UOS_IO_PREAD, .handle = (uint64_t)h, .offset = 1, .address = (uintptr_t)&ring_read, .bytes = 1};
    ring.submission[1] = (struct uos_io_submission){
        .operation = UOS_IO_PWRITE, .handle = (uint64_t)h, .offset = 3, .address = (uintptr_t)&ring_write, .bytes = 1};
    ring.sq_tail = 2;
    CHECK(
        uos_ioring_wait(&ring, 2, 1000) == 2 && ring.completion[0].result == 1 && ring.completion[1].result == 1 &&
        ring_read == 'H' && alias[3] == 'Q');
    CHECK(!uos_close((uint64_t)h));
    shared[2] = 'X';
    CHECK(!uos_munmap((void *)a, 3 * PAGE));
    h = uos_open(path, UOS_READ);
    CHECK(h > 0 && uos_mmap(0, 8, RW, UOS_MAP_SHARED, (uint64_t)h, 0) == UOS_EACCES);
    CHECK(uos_pread((uint64_t)h, &byte, 1, 2) == 1 && byte == 'X');
    CHECK(!uos_close((uint64_t)h) && !uos_remove(path, 0));
    int64_t fd = uos_nfd_open("/boot/LARGE.BIN", UOS_READ);
    CHECK(fd >= 0);
    int64_t boot = uos_mmap_fd(0, PAGE, RW, UOS_MAP_PRIVATE, (unsigned)fd, PAGE);
    CHECK(boot > 0 && !uos_nfd_close((unsigned)fd));
  private
    = (void *)(uintptr_t)boot;
    CHECK(private[0] == 7);
  private
    [0] = 91;
    CHECK(!uos_munmap((void *)private, PAGE));
    uos_puts("PASS: shared file aliases, sync, private CoW, fork, descriptor lifetime and writeback on unmap.\n");
    return 0;
}

static void arg(struct app_args *a, const char *word)
{
    a->offset[a->count++] = a->used;
    do {
        a->bytes[a->used++] = *word;
    } while (*word++);
}

static int exec_mapped(void)
{
    int64_t handle = uos_open(exec_path, RW | UOS_CREATE | UOS_TRUNC);
    CHECK(handle > 0 && uos_write_file((uint64_t)handle, "a", 1) == 1);
    int64_t address = uos_mmap(0, 1, RW, UOS_MAP_SHARED, (uint64_t)handle, 0);
    CHECK(address > 0 && !uos_close((uint64_t)handle));
    *(volatile char *)(uintptr_t)address = 'b';
    char number[24];
    unsigned end = sizeof(number) - 1;
    number[end] = 0;
    uint64_t value = (uint64_t)address;
    do {
        number[--end] = (char)('0' + value % 10);
        value /= 10;
    } while (value);
    struct app_args args = {0};
    arg(&args, "/boot/MMAPCHK.ELF");
    arg(&args, "clean");
    arg(&args, number + end);
    (void)uos_exec(&args);
    return failure(__LINE__);
}

static int exec_clean(void)
{
    char number[24];
    CHECK(uos_arg(2, number, sizeof(number)) > 0);
    uint64_t address = 0;
    for (const char *s = number; *s; ++s) {
        CHECK(*s >= '0' && *s <= '9' && address < UINT64_MAX / 10);
        address = address * 10 + (unsigned)(*s - '0');
    }
    CHECK(address && uos_getcwd((void *)(uintptr_t)address, 16) == UOS_EFAULT);
    int64_t handle = uos_open(exec_path, UOS_READ);
    char value;
    CHECK(handle > 0 && uos_pread((uint64_t)handle, &value, 1, 0) == 1 && value == 'b');
    CHECK(!uos_close((uint64_t)handle) && !uos_remove(exec_path, 0));
    uos_puts("PASS: exec cleared the old mappings and wrote back the shared page.\n");
    return 0;
}

static int dirty_budget(void)
{
    enum { PAGES = 34, BYTES = PAGES * PAGE };
    int64_t handle = uos_open("/data/dirty-budget", RW | UOS_CREATE | UOS_TRUNC);
    if (handle <= 0) {
        uos_puts("MMAPCHK open failed, error magnitude ");
        text_unsigned((uint64_t)-handle);
        uos_puts("\n");
        return failure(__LINE__);
    }
    int64_t resized = uos_ftruncate((uint64_t)handle, BYTES);
    if (resized) {
        uos_puts("MMAPCHK truncate failed, error magnitude ");
        text_unsigned((uint64_t)-resized);
        uos_puts("\n");
        return failure(__LINE__);
    }
    int64_t first = uos_mmap(0, BYTES, RW, UOS_MAP_SHARED, (uint64_t)handle, 0);
    int64_t second = uos_mmap(0, BYTES, RW, UOS_MAP_SHARED, (uint64_t)handle, 0);
    CHECK(first > 0 && second > 0);
    volatile unsigned char *a = (void *)(uintptr_t)first, *b = (void *)(uintptr_t)second;
    for (unsigned i = 0; i < PAGES; ++i) { a[i * PAGE] = (unsigned char)(i + 1); }
    CHECK(!uos_msync((void *)a, BYTES));
    for (unsigned i = 0; i < PAGES; ++i) {
        CHECK(b[i * PAGE] == i + 1);
        b[i * PAGE] = (unsigned char)(i + 101);
    }
    int64_t fd = uos_nfd_open("/data/dirty-budget", UOS_READ);
    CHECK(fd >= 0 && !uos_call4(UOS_SYS_NUMBERED_FD, UOS_NFD_SYNC, (uint64_t)fd, 0, 0) && !uos_nfd_close((unsigned)fd));
    for (unsigned i = 0; i < PAGES; ++i) { CHECK(a[i * PAGE] == i + 101); }
    CHECK(!uos_munmap((void *)a, BYTES) && !uos_munmap((void *)b, BYTES) && !uos_close((uint64_t)handle));
    uos_puts("PASS: shared dirty-page pressure, alias rearming, msync and fsync.\n");
    return 0;
}

int app_main(void)
{
    if (uos_argc() == 3) { return exec_clean(); }
    if (uos_argc() == 2) {
        char mode[12];
        CHECK(uos_arg(1, mode, sizeof(mode)) > 0);
        if (mode[0] == 'e') { return exec_mapped(); }
        if (mode[0] == 'b') { return dirty_budget(); }
        int64_t address = uos_mmap(0, PAGE, UOS_READ, ANON, 0, 0);
        CHECK(address > 0);
        volatile unsigned char *p = (void *)(uintptr_t)address;
        CHECK(!*p);
        if (mode[0] == 'n') {
            CHECK(!uos_mprotect((void *)p, PAGE, 0));
            return *p;
        }
        *p = 1;
        return failure(__LINE__);
    }
    return sparse() || files();
}
