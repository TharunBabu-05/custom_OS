#include "user.h"
#include "uos_mutex.h"

enum { PAGE = 4096, RW = UOS_READ | UOS_WRITE, ANON = UOS_MAP_PRIVATE | UOS_MAP_ANON };
static volatile uint32_t global = 7;
struct worker {
    uint64_t pid, tid, stack, heap;
    uint32_t ready, command;
};

static int failure(unsigned line)
{
    char digits[12];
    unsigned end = sizeof(digits) - 1;
    digits[end] = 0;
    do {
        digits[--end] = (char)('0' + line % 10);
        line /= 10;
    } while (line);
    uos_puts("FAIL: THRCHK line ");
    uos_puts(digits + end);
    uos_puts("\n");
    return 1;
}
#define CHECK(test) \
    do { \
        if (!(test)) { return failure(__LINE__); } \
    } while (0)

static uintptr_t thread_pointer(void)
{
    uintptr_t value;
    __asm__ volatile("mrs %0,tpidr_el0" : "=r"(value));
    return value;
}

static bool wait_change(volatile uint32_t *word)
{
    while (!__atomic_load_n(word, __ATOMIC_ACQUIRE)) {
        int64_t result = uos_word_wait(word, 0, 3000);
        if (result && result != UOS_EAGAIN) { return false; }
    }
    return true;
}

static int worker(void *arg)
{
    struct worker *data = arg;
    volatile uint64_t local = 0x31415926;
    if (thread_pointer() != (uintptr_t)data || uos_getpid() != (int64_t)data->pid ||
        uos_open("/boot/HELLO.ELF", UOS_READ) != UOS_EACCES) {
        return 90;
    }
    data->tid = (uint64_t)uos_gettid();
    data->stack = (uintptr_t)&local;
    uint64_t fp = data->tid + 100;
    __asm__ volatile("fmov d8,%0" ::"r"(fp) : "v8");
    __atomic_store_n(&data->ready, 1, __ATOMIC_RELEASE);
    if (uos_word_wake(&data->ready, 1) < 0 || !wait_change(&data->command) || uos_sleep_ms(20)) { return 91; }
    uint64_t restored;
    __asm__ volatile("fmov %0,d8" : "=r"(restored));
    if (restored != fp || thread_pointer() != (uintptr_t)data || local != 0x31415926 || global != 29) { return 92; }
    volatile uint64_t *heap = (void *)(uintptr_t)data->heap;
    if (*heap != global) { return 93; }
    *heap = 61;
    return 17;
}

static int guard(void *arg)
{
    (void)arg;
    uintptr_t sp;
    __asm__ volatile("mov %0,sp" : "=r"(sp));
    uintptr_t top = (sp + PAGE - 1) & ~(uintptr_t)(PAGE - 1);
    volatile uint32_t *page = (void *)(top - (UOS_THREAD_STACK_PAGES + 1) * PAGE);
    return (int)*page;
}

static int revoked(void *arg) { return uos_word_wait(arg, 0, 3000) == UOS_EFAULT ? 23 : 94; }
struct files {
    unsigned file, timer, opened;
};
static int descriptor_worker(void *argument)
{
    struct files *files = argument;
    struct uos_poll_fd event = {.fd = (int32_t)files->timer, .events = UOS_EVENT_READ, .flags = UOS_POLL_EDGE};
    uint64_t expiries = 0;
    char byte;
    if (uos_poll(&event, 1, 4000) != 1 || event.revents != UOS_EVENT_READ ||
        uos_nfd_read(files->timer, &expiries, sizeof(expiries)) != (int64_t)sizeof(expiries) || expiries != 1 ||
        uos_nfd_close(files->timer) || uos_nfd_read(files->file, &byte, 1) != 1 || byte != 'A') {
        return 95;
    }
    int64_t fd = uos_nfd_open("/boot/HELLO.ELF", UOS_READ);
    if (fd < 0) { return 96; }
    files->opened = (unsigned)fd;
    return 19;
}

static int descriptors(void)
{
    static const char path[] = "/tmp/clone-table";
    int64_t file = uos_nfd_open(path, RW | UOS_CREATE | UOS_EXCL);
    CHECK(file >= 0 && uos_nfd_write((unsigned)file, "AB", 2) == 2 && !uos_nfd_seek((unsigned)file, 0, UOS_SEEK_SET));
    int64_t timer = uos_nfd_timer_open();
    CHECK(timer >= 0 && !uos_nfd_timer_arm_us((unsigned)timer, 50000, 0));
    struct files files = {.file = (unsigned)file, .timer = (unsigned)timer};
    CHECK(
        uos_call(
            UOS_SYS_CLONE, (uintptr_t)descriptor_worker, (uintptr_t)&files, 0, (uintptr_t)uos_thread_return,
            UOS_CLONE_VM, 0) == UOS_ERROR);
    int64_t tid = uos_clone(descriptor_worker, &files, 0);
    CHECK(tid > 0 && uos_thread_join((uint64_t)tid) == 19);
    char byte;
    CHECK(uos_nfd_read(files.file, &byte, 1) == 1 && byte == 'B');
    /* Closing the timer made its slot available for the worker's file. */
    CHECK(files.opened == files.timer && uos_nfd_read(files.opened, &byte, 1) == 1 && byte == 0x7f);
    CHECK(!uos_nfd_close(files.opened) && !uos_nfd_close(files.file) && !uos_remove(path, 0));
    uos_puts("PASS: clone shares descriptor allocation, close, file offsets and readiness.\n");
    return 0;
}

struct ring_replacement {
    struct uos_ioring *ring;
    unsigned from, to;
};
static int ring_replacer(void *arg)
{
    struct ring_replacement *change = arg;
    if (uos_sleep_ms(50)) { return 1; }
    change->ring->submission[0].tag = 99;
    return uos_nfd_dup2(change->from, change->to, 0) == change->to ? 0 : 1;
}

static int ring_lifetime(void)
{
    int first[2], second[2];
    char byte = 0;
    struct uos_ioring ring;
    CHECK(!uos_pipe(first, 0) && !uos_pipe(second, 0));
    CHECK(uos_nfd_write((unsigned)second[1], "n", 1) == 1);
    CHECK(uos_ioring_setup(&ring) == UOS_IORING_ENTRIES);
    ring.submission[0] = (struct uos_io_submission){
        .operation = UOS_IO_RECV, .handle = (unsigned)first[0], .address = (uintptr_t)&byte, .bytes = 1, .tag = 19};
    ring.sq_tail = 1;
    struct ring_replacement change = {&ring, (unsigned)second[0], (unsigned)first[0]};
    int64_t tid = uos_clone(ring_replacer, &change, 0);
    CHECK(tid > 0 && uos_ioring_wait(&ring, 1, 3000) == 1);
    CHECK(
        !uos_thread_join((uint64_t)tid) && byte == 0 && ring.sq_head == 1 && ring.cq_tail == 1 &&
        ring.completion[0].tag == 19 && ring.completion[0].result == UOS_EBADF);
    CHECK(uos_nfd_read((unsigned)first[0], &byte, 1) == 1 && byte == 'n');
    CHECK(uos_ioring_setup(&ring) == UOS_IORING_ENTRIES);
    ring.submission[0] = (struct uos_io_submission){
        .operation = UOS_IO_RECV, .handle = (unsigned)first[0], .address = (uintptr_t)&byte, .bytes = 1, .tag = 77};
    ring.sq_tail = 1;
    CHECK(
        uos_ioring_wait(&ring, 1, 10) == UOS_ETIMEDOUT && ring.sq_head == 1 && ring.cq_tail == 1 &&
        ring.completion[0].result == UOS_ETIMEDOUT && ring.completion[0].tag == 77);
    CHECK(
        !uos_nfd_close((unsigned)first[0]) && !uos_nfd_close((unsigned)first[1]) &&
        !uos_nfd_close((unsigned)second[0]) && !uos_nfd_close((unsigned)second[1]));
    uos_puts("PASS: blocked ring descriptor reuse, immutable SQEs and one timeout completion.\n");
    return 0;
}

static bool blocked(uint64_t tid)
{
    for (unsigned attempt = 0; attempt < 200; ++attempt) {
        uint64_t cursor = 0;
        do {
            struct uos_process_page page;
            if (uos_processes_page(&page, cursor)) { return false; }
            for (unsigned i = 0; i < page.count; ++i) {
                const struct uos_process_entry *row = &page.entries[i].process;
                if (row->pid == tid && row->state == UOS_PROCESS_WORD_WAIT) {
                    return (row->flags & UOS_PROCESS_THREAD) != 0;
                }
            }
            cursor = page.next_cursor;
        } while (cursor);
        if (uos_sleep_ms(5)) { return false; }
    }
    return false;
}
struct mutex_data {
    struct uos_mutex lock;
    uint32_t count;
};
static int acquire(void *argument)
{
    struct mutex_data *data = argument;
    if (uos_mutex_lock(&data->lock)) { return 97; }
    uint32_t next = data->count + 1;
    if (uos_sleep_ms(10)) { return 98; }
    data->count = next;
    return uos_mutex_unlock(&data->lock) ? 99 : 0;
}

static int mutexes(void)
{
    int64_t address = uos_alloc_pages(1);
    CHECK(address > 0);
    struct mutex_data *data = (void *)(uintptr_t)address;
    CHECK(!uos_mutex_lock(&data->lock));
    int64_t first = uos_clone(acquire, data, 0), second = uos_clone(acquire, data, 0);
    CHECK(first > 0 && second > 0 && blocked((uint64_t)first) && blocked((uint64_t)second));
    CHECK(!data->count);
    data->count = 40;
    CHECK(!uos_mutex_unlock(&data->lock));
    CHECK(!uos_thread_join((uint64_t)first) && !uos_thread_join((uint64_t)second) && data->count == 42);
    int64_t last = uos_clone(revoked, &data->lock.word, 0);
    CHECK(last > 0 && blocked((uint64_t)last));
    CHECK(!uos_free_pages(data) && uos_thread_join((uint64_t)last) == 23);
    uos_puts("PASS: contended mutex sleeps and wakes, excludes peers, and handles heap release.\n");
    return 0;
}

static int counted(void *argument)
{
    ++*(volatile unsigned *)argument;
    return 0;
}

/* thrchk fdrace: four threads of one process race dup2, read, write, seek
 * and close on descriptors that share one RAMFS file (task 529). Each
 * thread dups the file into its own slot and closes its neighbour's, so a
 * read either returns the file's only byte value or fails with EBADF. */
enum { RACE_THREADS = 4, RACE_ROUNDS = 400, RACE_SLOT = 24 };
struct race {
    unsigned base, id;
    const char *reader;
    uint64_t reads, refused, closes, opens;
};
static struct race races[RACE_THREADS];
static volatile uint32_t race_start;

static bool race_result(int64_t result, int64_t expected) { return result == expected || result == UOS_EBADF; }

static int racer(void *arg)
{
    struct race *r = arg;
    if (!wait_change(&race_start)) { return 80; }
    unsigned own = RACE_SLOT + r->id, next = RACE_SLOT + (r->id + 1) % RACE_THREADS;
    for (unsigned i = 0; i < RACE_ROUNDS; ++i) {
        if (uos_nfd_dup2(r->base, own, 0) != own) { return 81; }
        if ((i & 3) == 2) {
            /* Make this slot the only holder of a file, so the neighbour's
             * close or the next dup2 releases it while others may read. */
            int64_t extra = uos_nfd_open(r->reader, UOS_READ);
            if (extra < 0 || uos_nfd_dup2((unsigned)extra, own, 0) != own || uos_nfd_close((unsigned)extra)) {
                return 86;
            }
            ++r->opens;
        }
        char byte = 0;
        if (!race_result(uos_nfd_seek(own, 0, UOS_SEEK_SET), 0)) { return 82; }
        int64_t n = uos_nfd_read(own, &byte, 1);
        if (n == 1 && (byte == 'x' || byte == 'y')) {
            ++r->reads;
        } else if (n == UOS_EBADF) {
            ++r->refused;
        } else if (n != 0) {
            return 83;
        }
        if (!(i & 3) && !race_result(uos_nfd_write(own, "x", 1), 1)) { return 84; }
        if (i & 1) {
            if (!race_result(uos_nfd_close(next), 0)) { return 85; }
            ++r->closes;
        }
    }
    return 0;
}

/* Append text and a number; the whole line goes out in one write so that
 * two racing processes cannot interleave inside it. */
static unsigned put_field(char *line, unsigned at, const char *text, uint64_t value)
{
    while (*text) { line[at++] = *text++; }
    char digits[21];
    unsigned end = sizeof(digits) - 1;
    digits[end] = 0;
    do {
        digits[--end] = (char)('0' + value % 10);
        value /= 10;
    } while (value);
    while (digits[end]) { line[at++] = digits[end++]; }
    return at;
}

static int fdrace(void)
{
    char path[40] = "/tmp/fdrace-", digits[21];
    unsigned n = 12, end = sizeof(digits) - 1;
    digits[end] = 0;
    uint64_t pid = (uint64_t)uos_getpid();
    do {
        digits[--end] = (char)('0' + pid % 10);
        pid /= 10;
    } while (pid);
    while (digits[end]) { path[n++] = digits[end++]; }
    path[n] = 0;
    char reader[44];
    for (unsigned i = 0; i <= n; ++i) { reader[i] = path[i]; }
    reader[n] = 'r';
    reader[n + 1] = 0;
    int64_t file = uos_nfd_open(reader, RW | UOS_CREATE | UOS_EXCL);
    CHECK(file >= 0);
    for (unsigned i = 0; i < 64; ++i) { CHECK(uos_nfd_write((unsigned)file, "y", 1) == 1); }
    CHECK(!uos_nfd_close((unsigned)file));
    file = uos_nfd_open(path, RW | UOS_CREATE | UOS_EXCL);
    CHECK(file >= 0 && file < RACE_SLOT);
    for (unsigned i = 0; i < 64; ++i) { CHECK(uos_nfd_write((unsigned)file, "x", 1) == 1); }
    int64_t tids[RACE_THREADS] = {0};
    for (unsigned i = 0; i < RACE_THREADS; ++i) {
        races[i] = (struct race){.base = (unsigned)file, .id = i, .reader = reader};
    }
    for (unsigned i = 1; i < RACE_THREADS; ++i) {
        tids[i] = uos_thread_create(racer, &races[i], 0);
        if (tids[i] <= 0) {
            char line[48];
            unsigned at = put_field(line, 0, "FAIL: fdrace thread create error=", (uint64_t)-tids[i]);
            line[at++] = '\n';
            line[at] = 0;
            uos_puts(line);
            return 1;
        }
    }
    __atomic_store_n(&race_start, 1, __ATOMIC_RELEASE);
    CHECK(uos_word_wake(&race_start, RACE_THREADS) >= 0);
    CHECK(racer(&races[0]) == 0);
    for (unsigned i = 1; i < RACE_THREADS; ++i) { CHECK(uos_thread_join((uint64_t)tids[i]) == 0); }
    uint64_t reads = 0, refused = 0, closes = 0, opens = 0;
    for (unsigned i = 0; i < RACE_THREADS; ++i) {
        reads += races[i].reads;
        opens += races[i].opens;
        refused += races[i].refused;
        closes += races[i].closes;
        CHECK(race_result(uos_nfd_close(RACE_SLOT + i), 0));
    }
    char byte;
    CHECK(!uos_nfd_seek((unsigned)file, 0, UOS_SEEK_SET) && uos_nfd_read((unsigned)file, &byte, 1) == 1 && byte == 'x');
    CHECK(!uos_nfd_close((unsigned)file) && !uos_remove(path, 0) && !uos_remove(reader, 0));
    CHECK(reads > 0 && closes == RACE_THREADS * RACE_ROUNDS / 2);
    char line[160];
    unsigned at = put_field(line, 0, "PASS: fdrace four threads read=", reads);
    at = put_field(line, at, " refused=", refused);
    at = put_field(line, at, " closes=", closes);
    at = put_field(line, at, " opens=", opens);
    for (const char *tail = " with every read whole or EBADF.\n"; *tail;) { line[at++] = *tail++; }
    line[at] = 0;
    uos_puts(line);
    return 0;
}

/* thrchk churn [N]: create and join N threads one after another (default
 * 1,000), so the kernel can be checked for leaked stacks and pages. */
static int churn(void)
{
    unsigned cycles = 1000, done = 0;
    char count[12];
    if (uos_argc() > 2 && uos_arg(2, count, sizeof(count)) > 0) {
        cycles = 0;
        for (const char *c = count; *c >= '0' && *c <= '9'; ++c) { cycles = cycles * 10 + (unsigned)(*c - '0'); }
    }
    for (unsigned i = 0; i < cycles; ++i) {
        int64_t tid = uos_thread_create(counted, (void *)&done, 0);
        CHECK(tid > 0 && uos_thread_join((uint64_t)tid) == 0);
    }
    CHECK(done == cycles);
    char text[12];
    unsigned at = sizeof(text) - 1;
    text[at] = 0;
    do {
        text[--at] = (char)('0' + cycles % 10);
        cycles /= 10;
    } while (cycles);
    uos_puts("PASS: thread create and exit cycles=");
    uos_puts(text + at);
    uos_puts("\n");
    return 0;
}

static int sleeper(void *argument)
{
    for (unsigned i = 0; i < 20; ++i) { CHECK(uos_sleep_ms(5) == 0); }
    ++*(volatile unsigned *)argument;
    return 0;
}

/* thrchk sleep: two threads sleep 20 times each while the main thread
 * keeps computing; the kernel parks the sleeps inside the kernel. */
static int sleepers(void)
{
    volatile unsigned done = 0;
    int64_t first = uos_thread_create(sleeper, (void *)&done, 0);
    int64_t second = uos_thread_create(sleeper, (void *)&done, 0);
    CHECK(first > 0 && second > 0);
    uint64_t spins = 0;
    while (done < 2) { ++spins; }
    CHECK(uos_thread_join((uint64_t)first) == 0 && uos_thread_join((uint64_t)second) == 0);
    CHECK(spins > 0 && uos_sleep_ms(1) == 0);
    uos_puts("PASS: two threads slept 40 times while the main thread computed.\n");
    return 0;
}

/* THRCHK threads N (task 547): N threads (even, up to UOS_THREADS_MAX) start
 * together from a futex barrier. Each round takes a sleeping mutex around a
 * shared counter, bumps an atomic counter, and hands a condition word back
 * and forth with its partner thread (futex wait and wake). */
enum { STRESS_ROUNDS = 200 };
static struct uos_mutex stress_lock;
static volatile uint32_t stress_start, stress_ping[UOS_THREADS_MAX / 2];
static uint64_t stress_counter, stress_atomic, stress_waits;
static unsigned stress_ids[UOS_THREADS_MAX];

static int stress_worker(void *argument)
{
    unsigned id = *(const unsigned *)argument, pair = id / 2;
    while (!__atomic_load_n(&stress_start, __ATOMIC_ACQUIRE)) { (void)uos_word_wait(&stress_start, 0, 1000); }
    for (unsigned round = 0; round < STRESS_ROUNDS; ++round) {
        if (uos_mutex_lock(&stress_lock)) { return 1; }
        ++stress_counter;
        if (uos_mutex_unlock(&stress_lock)) { return 2; }
        __atomic_fetch_add(&stress_atomic, 1, __ATOMIC_RELAXED);
        uint32_t turn = round * 2 + (id & 1), seen;
        while ((seen = __atomic_load_n(&stress_ping[pair], __ATOMIC_ACQUIRE)) != turn) {
            if (seen > turn) { return 3; }
            __atomic_fetch_add(&stress_waits, 1, __ATOMIC_RELAXED);
            (void)uos_word_wait(&stress_ping[pair], seen, 100);
        }
        __atomic_store_n(&stress_ping[pair], turn + 1, __ATOMIC_RELEASE);
        if (uos_word_wake(&stress_ping[pair], 1) < 0) { return 4; }
    }
    return 0;
}

static int thread_stress(const char *text)
{
    unsigned count = 0;
    for (const char *p = text; *p >= '0' && *p <= '9' && count <= UOS_THREADS_MAX; ++p) {
        count = count * 10 + (unsigned)(*p - '0');
    }
    CHECK(count >= 2 && count <= UOS_THREADS_MAX && !(count & 1));
    int64_t tids[UOS_THREADS_MAX];
    for (unsigned i = 0; i < count; ++i) {
        stress_ids[i] = i;
        tids[i] = uos_thread_create(stress_worker, &stress_ids[i], 0);
        CHECK(tids[i] > 0);
    }
    __atomic_store_n(&stress_start, 1, __ATOMIC_RELEASE);
    CHECK(uos_word_wake(&stress_start, count) >= 0);
    unsigned failures = 0;
    for (unsigned i = 0; i < count; ++i) { failures += uos_thread_join((uint64_t)tids[i]) != 0; }
    CHECK(!failures);
    CHECK(stress_counter == (uint64_t)count * STRESS_ROUNDS && stress_atomic == stress_counter);
    for (unsigned pair = 0; pair < count / 2; ++pair) { CHECK(stress_ping[pair] == 2 * STRESS_ROUNDS); }
    char line[160];
    unsigned at = put_field(line, 0, "PASS: threads count=", count);
    at = put_field(line, at, " mutex_increments=", (uint32_t)stress_counter);
    at = put_field(line, at, " condition_handoffs=", count * STRESS_ROUNDS);
    at = put_field(line, at, " futex_waits=", (uint32_t)stress_waits);
    line[at++] = '\n';
    line[at] = 0;
    uos_puts(line);
    return 0;
}

int app_main(void)
{
    CHECK(thread_pointer() == 0 && uos_gettid() == uos_getpid());
    char mode[16];
    if (uos_argc() > 1 && uos_arg(1, mode, sizeof(mode)) > 0) {
        if (mode[0] == 'd') { return descriptors(); }
        if (mode[0] == 'f') { return fdrace(); }
        if (mode[0] == 'r') { return ring_lifetime(); }
        if (mode[0] == 'm') { return mutexes(); }
        if (mode[0] == 'c') { return churn(); }
        if (mode[0] == 's') { return sleepers(); }
        if (mode[0] == 't' && uos_argc() == 3) {
            char count[8];
            CHECK(uos_arg(2, count, sizeof(count)) > 0);
            return thread_stress(count);
        }
    }
    int64_t map = uos_mmap(0, PAGE, RW, ANON, 0, 0);
    CHECK(map > 0);
    struct worker *data = (void *)(uintptr_t)map;
    if (uos_argc() > 1) {
        int64_t orphan = uos_thread_create(revoked, &data->command, 0);
        CHECK(orphan > 0 && blocked((uint64_t)orphan));
        uos_puts("PASS: owner exited with a blocked thread.\n");
        return 0;
    }
    CHECK(uos_thread_create(0, 0, 0) == UOS_EFAULT);
    CHECK(uos_thread_join((uint64_t)uos_gettid()) == UOS_ECHILD);
    CHECK(uos_word_wait(&data->command, 0, 0) == UOS_EFAULT);
    data[0].pid = data[1].pid = (uint64_t)uos_getpid();
    int64_t first = uos_thread_create(worker, &data[0], (uintptr_t)&data[0]);
    int64_t second = uos_thread_create(worker, &data[1], (uintptr_t)&data[1]);
    CHECK(first > 0 && second > 0 && first != second);
    CHECK(wait_change(&data[0].ready) && wait_change(&data[1].ready));
    CHECK(data[0].tid == (uint64_t)first && data[1].tid == (uint64_t)second);
    CHECK((data[0].stack / PAGE) != (data[1].stack / PAGE) && thread_pointer() == 0);
    CHECK(uos_munmap((void *)(uintptr_t)(data[0].stack & ~(uint64_t)(PAGE - 1)), PAGE) == UOS_EBUSY);
    CHECK(uos_wait((uint64_t)first) == UOS_ERROR && uos_fork() == UOS_EBUSY);
    struct app_args empty = {0};
    CHECK(uos_exec(&empty) == UOS_EBUSY);
    int64_t third = uos_thread_create(guard, 0, 0);
    /* Three threads no longer exhaust the process (task 547): a fourth
     * starts unless the foreground slots have run out. */
    int64_t fourth = uos_thread_create(guard, 0, 0);
    CHECK(third > 0 && (fourth > 0 || fourth == UOS_ENOSPC));
    CHECK(fourth < 0 || uos_thread_join((uint64_t)fourth) == 125);
    CHECK(uos_thread_join((uint64_t)third) == 125 && uos_thread_join((uint64_t)third) == UOS_ECHILD);

    int64_t heap = uos_alloc_pages(1);
    CHECK(heap > 0);
    volatile uint64_t *heap_words = (void *)(uintptr_t)heap;
    global = 29;
    heap_words[0] = heap_words[1] = 29;
    for (unsigned i = 0; i < 2; ++i) {
        data[i].heap = (uint64_t)heap + i * sizeof(*heap_words);
        __atomic_store_n(&data[i].command, 1, __ATOMIC_RELEASE);
        CHECK(uos_word_wake(&data[i].command, 1) >= 0);
    }
    CHECK(uos_thread_join((uint64_t)first) == 17 && uos_thread_join((uint64_t)second) == 17);
    CHECK(heap_words[0] == 61 && heap_words[1] == 61 && !uos_free_pages((void *)(uintptr_t)heap));
    CHECK(uos_thread_join((uint64_t)first) == UOS_ECHILD);
    data->ready = 0;
    int64_t last = uos_thread_create(revoked, &data->ready, 0);
    CHECK(last > 0 && blocked((uint64_t)last));
    CHECK(!uos_munmap(data, PAGE) && uos_thread_join((uint64_t)last) == 23);
    CHECK(uos_word_wake((void *)(uintptr_t)map, 1) == UOS_EFAULT);
    uos_puts("PASS: shared threads, guarded stacks, per-thread registers, join and mapping revocation.\n");
    return 0;
}
