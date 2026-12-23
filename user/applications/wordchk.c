#include "user.h"

enum { PAGE = 4096, RW = UOS_READ | UOS_WRITE, WAIT_MS = 6000 };
static const char path[] = "/tmp/word-check";

static int failure(unsigned line)
{
    char decimal[12];
    unsigned at = sizeof(decimal) - 1;
    decimal[at] = 0;
    do {
        decimal[--at] = (char)('0' + line % 10);
        line /= 10;
    } while (line);
    uos_puts("FAIL: WORDCHK line ");
    uos_puts(decimal + at);
    uos_puts("\n");
    return 1;
}
#define CHECK(test) \
    do { \
        if (!(test)) { return failure(__LINE__); } \
    } while (0)

static _Noreturn void child_exit(int code)
{
    (void)uos_call2(UOS_SYS_EXIT, (unsigned)code, 0);
    for (;;) {}
}

static bool waiting(uint64_t pid)
{
    for (unsigned attempt = 0; attempt < 200; ++attempt) {
        struct uos_child_info child;
        if (uos_child_poll(pid, &child) || child.finished) { return false; }
        if (child.state == UOS_PROCESS_WORD_WAIT) { return true; }
        if (uos_sleep_ms(5)) { return false; }
    }
    return false;
}

static int alias_reader(uint64_t handle, uint64_t original, unsigned slot)
{
    CHECK(!uos_munmap((void *)(uintptr_t)original, 8));
    void *different = (void *)(uintptr_t)(original + (slot + 1) * PAGE);
    int64_t address = uos_mmap(different, 8, UOS_READ, UOS_MAP_SHARED, handle, 0);
    CHECK(address == (int64_t)(uintptr_t)different && !uos_close(handle));
    volatile uint32_t *words = (void *)(uintptr_t)address;
    CHECK(uos_word_wake(words, 1) == UOS_EFAULT);
    CHECK(!uos_word_wait(words, 1, WAIT_MS));
    CHECK(__atomic_load_n(words, __ATOMIC_ACQUIRE) == 42 && words[1] == 17);
    CHECK(!uos_munmap((void *)words, 8));
    return 0;
}

static int aliases(void)
{
    int64_t handle = uos_open(path, RW | UOS_CREATE | UOS_EXCL);
    const uint32_t initial[] = {1, 17};
    CHECK(handle > 0 && uos_write_file((uint64_t)handle, initial, sizeof(initial)) == (int64_t)sizeof(initial));
    int64_t address = uos_mmap(0, sizeof(initial), RW, UOS_MAP_SHARED, (uint64_t)handle, 0);
    CHECK(address > 0);
    volatile uint32_t *words = (void *)(uintptr_t)address;
    CHECK(uos_word_wait(words, 0, WAIT_MS) == UOS_EAGAIN);
    CHECK(uos_word_wait(words, 1, 0) == UOS_ETIMEDOUT && uos_word_wait(words, 1, 10) == UOS_ETIMEDOUT);
    CHECK(uos_word_wait((const volatile uint32_t *)(uintptr_t)(address + 1), 1, 0) == UOS_EFAULT);
    CHECK(uos_word_wait(words + 2, 0, 0) == UOS_EFAULT);
    CHECK(uos_word_wait(words, 1, UOS_WAIT_MAX_MS + 1) == UOS_ERROR);
    int64_t private = uos_mmap(0, sizeof(initial), RW, UOS_MAP_PRIVATE, (uint64_t)handle, 0);
    CHECK(private > 0 && uos_word_wait((void *)(uintptr_t)private, 1, 0) == UOS_EFAULT);
    CHECK(!uos_munmap((void *)(uintptr_t)private, sizeof(initial)));

    int64_t first = uos_fork();
    CHECK(first >= 0);
    if (!first) { child_exit(alias_reader((uint64_t)handle, (uint64_t)address, 0)); }
    int64_t second = uos_fork();
    CHECK(second >= 0);
    if (!second) { child_exit(alias_reader((uint64_t)handle, (uint64_t)address, 1)); }
    CHECK(waiting((uint64_t)first) && waiting((uint64_t)second));
    int64_t alias = uos_mmap(0, sizeof(initial), RW, UOS_MAP_SHARED, (uint64_t)handle, 0);
    CHECK(alias > 0 && !uos_close((uint64_t)handle));
    volatile uint32_t *wake_words = (void *)(uintptr_t)alias;
    CHECK(uos_word_wake(wake_words + 1, 2) == 0 && uos_word_wake(wake_words, 0) == 0);
    __atomic_store_n(words, 42, __ATOMIC_RELEASE);
    CHECK(uos_word_wake(wake_words, 1) == 1 && uos_word_wake(wake_words, 2) == 1 && uos_word_wake(wake_words, 2) == 0);
    CHECK(!uos_wait((uint64_t)first) && !uos_wait((uint64_t)second));
    CHECK(!uos_munmap((void *)wake_words, sizeof(initial)) && !uos_munmap((void *)words, sizeof(initial)));
    CHECK(!uos_remove(path, 0));
    uos_puts("PASS: shared word aliases, expected-value checks, deadlines and bounded wake.\n");
    return 0;
}

static int region_reader(uint64_t parent, bool cancel)
{
    struct uos_message message;
    CHECK(!uos_ipc_recv(parent, &message, WAIT_MS) && message.bytes == 8);
    uint64_t token = 0;
    for (unsigned i = 0; i < 8; ++i) { token |= (uint64_t)message.data[i] << (8 * i); }
    int64_t address = uos_vm_map(token);
    CHECK(address > 0);
    volatile uint32_t *word = (void *)(uintptr_t)address;
    if (cancel) {
        (void)uos_word_wait(word, 0, WAIT_MS);
        return failure(__LINE__);
    }
    CHECK(!uos_word_wait(word, 0, WAIT_MS) && __atomic_load_n(word, __ATOMIC_ACQUIRE) == 7);
    CHECK(uos_word_wait(word, 7, WAIT_MS) == UOS_EINTR);
    CHECK(uos_word_wait(word, 7, WAIT_MS) == UOS_EINTR && uos_signal_wait(0) == UOS_SIGUSR1);
    CHECK(uos_word_wait(word, 7, WAIT_MS) == UOS_EFAULT && uos_vm_unmap(token) == UOS_ENOENT);
    return 0;
}

static int region(bool cancel)
{
    uint64_t parent = (uint64_t)uos_getpid();
    int64_t child = uos_fork();
    CHECK(child >= 0);
    if (!child) { child_exit(region_reader(parent, cancel)); }
    uint64_t token;
    int64_t address = uos_vm_create((uint64_t)child, 1, UOS_READ, &token);
    CHECK(address > 0 && token);
    volatile uint32_t *word = (void *)(uintptr_t)address;
    struct uos_message message = {.peer = (uint64_t)child, .bytes = 8};
    for (unsigned i = 0; i < 8; ++i) { message.data[i] = (unsigned char)(token >> (8 * i)); }
    CHECK(!uos_ipc_send(&message, WAIT_MS) && waiting((uint64_t)child));
    if (cancel) {
        CHECK(!uos_child_cancel((uint64_t)child) && !uos_word_wake(word, 1) && uos_wait((uint64_t)child) == 130);
    } else {
        __atomic_store_n(word, 7, __ATOMIC_RELEASE);
        CHECK(uos_word_wake(word, 1) == 1 && waiting((uint64_t)child));
        CHECK(!uos_signal_send((uint64_t)child, UOS_SIGUSR1) && waiting((uint64_t)child));
        CHECK(!uos_vm_revoke(token) && !uos_word_wake(word, 1) && !uos_wait((uint64_t)child));
    }
    CHECK(!uos_vm_unmap(token) && uos_word_wake(word, 1) == UOS_EFAULT);
    return 0;
}

int app_main(void)
{
    if (aliases() || region(false) || region(true)) { return 1; }
    uos_puts("PASS: word waits interrupt on signals and revocation and clean up on cancellation.\n");
    return 0;
}
