/* ckcount: a counter for process checkpoints (task 579). It keeps its count
 * in data, on the stack, in a heap page and in an anonymous mapping, logs
 * to an open file, owns a pipe and a timer, then stops at 1000 waiting for a
 * line. Saved there (Ctrl+Z, then `checkpoint PID FILE`) and restored, even
 * after a reboot (`restore FILE`), it checks that everything came back and
 * counts on to 2000. `ckcount socket` also holds a socket, which a
 * checkpoint must refuse. */
#include "libc.h"
#include "user.h"

static volatile uint64_t counter = 7; /* in the data segment */

static bool log_line(int fd, const char *text) { return uos_nfd_write((unsigned)fd, text, uos_length(text)) > 0; }

int app_main(void)
{
    char mode[16] = "", line[32];
    if (uos_argc() > 1 && uos_arg(1, mode, sizeof(mode)) < 0) { return 2; }
    int64_t heap_page = uos_alloc_pages(1);
    int64_t mapped = uos_mmap(NULL, 4096, UOS_READ | UOS_WRITE, UOS_MAP_PRIVATE | UOS_MAP_ANON, 0, 0);
    int64_t file = uos_nfd_open("/data/ckcount.log", UOS_READ | UOS_WRITE | UOS_CREATE | UOS_TRUNC);
    int pipe[2];
    int64_t timer = uos_nfd_timer_open();
    if (heap_page <= 0 || mapped <= 0 || file < 0 || timer < 0 || uos_pipe(pipe, 0)) {
        uos_puts("ckcount: setup failed\n");
        return 2;
    }
    if (!strcmp(mode, "socket") &&
        uos_call4(UOS_SYS_NUMBERED_FD, UOS_NFD_SOCKET, UOS_AF_UNIX, UOS_SOCK_STREAM, 0) < 0) {
        uos_puts("ckcount: socket failed\n");
        return 2;
    }
    volatile uint64_t *heap = (volatile uint64_t *)(uintptr_t)heap_page, *map = (volatile uint64_t *)(uintptr_t)mapped;
    volatile uint64_t stack = 0;
    for (counter = 1; counter <= 1000; ++counter) {
        heap[0] = counter;
        map[0] = counter * 3;
        stack = counter * 5;
        if (counter % 250 == 0) {
            char text[24], back = 0;
            snprintf(text, sizeof(text), "count %llu\n", (unsigned long long)counter);
            printf("ckcount %s", text);
            if (!log_line((int)file, text) || uos_nfd_write((unsigned)pipe[1], "p", 1) != 1 ||
                uos_nfd_read((unsigned)pipe[0], &back, 1) != 1 || back != 'p') {
                uos_puts("ckcount: file or pipe failed\n");
                return 2;
            }
        }
    }
    counter = 1000;
    /* Fires 2 s from now: a restored timer must still be armed. */
    if (uos_nfd_timer_arm_us((unsigned)timer, 2000000, 0)) { return 2; }
    uos_puts("ckcount 1000 ready\n");
    int64_t got;
    unsigned interrupted = 0;
    while ((got = uos_readline(line, sizeof(line))) == UOS_EINTR) { ++interrupted; }
    bool memory = counter == 1000 && heap[0] == 1000 && map[0] == 3000 && stack == 5000;
    char back = 0;
    bool piped =
        uos_nfd_write((unsigned)pipe[1], "q", 1) == 1 && uos_nfd_read((unsigned)pipe[0], &back, 1) == 1 && back == 'q';
    struct uos_poll_fd wait = {.fd = (int)timer, .events = UOS_EVENT_READ};
    bool timed = uos_poll(&wait, 1, 5000) == 1 && (wait.revents & UOS_EVENT_READ);
    bool logged = log_line((int)file, "resumed\n");
    char text[96] = {0};
    int64_t reader = uos_open("/data/ckcount.log", UOS_READ);
    int64_t n = reader >= 0 ? uos_read((uint64_t)reader, text, sizeof(text) - 1) : -1;
    if (reader >= 0) { (void)uos_close((uint64_t)reader); }
    logged = logged && n > 0 && !strcmp(text, "count 250\ncount 500\ncount 750\ncount 1000\nresumed\n");
    for (counter = 1001; counter <= 2000; ++counter) {
        heap[0] = counter;
        map[0] = counter * 3;
    }
    printf(
        "ckcount done %llu line=%s interrupted=%u memory=%s pipe=%s timer=%s file=%s\n",
        (unsigned long long)(counter - 1), got > 0 ? line : "-", interrupted, memory ? "ok" : "bad",
        piped ? "ok" : "bad", timed ? "ok" : "bad", logged ? "ok" : "bad");
    return memory && piped && timed && logged ? 0 : 1;
}
