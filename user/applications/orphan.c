#include "user.h"
#include "libc.h"

static int adoption_check(void)
{
    int64_t child = uos_fork();
    if (child < 0) { return 1; }
    if (child) { return 0; }
    uint64_t pid = (uint64_t)uos_getpid();
    static struct uos_process_page page;
    for (unsigned attempt = 0; attempt < 50; ++attempt) {
        uint64_t cursor = 0;
        do {
            if (uos_processes_page(&page, cursor) || page.count > UOS_PROCESS_PAGE_MAX) { return 2; }
            for (unsigned i = 0; i < page.count; ++i) {
                const struct uos_process_entry *entry = &page.entries[i].process;
                if (entry->pid == pid && entry->parent_pid == 1) {
                    uos_puts("orphan: adopted by PID 1\n");
                    return 17;
                }
            }
            cursor = page.next_cursor;
        } while (cursor);
        (void)uos_sleep_ms(20);
    }
    return 2;
}

int app_main(void)
{
    char mode[12];
    if (uos_argc() == 2 && uos_arg(1, mode, sizeof(mode)) > 0 && !strcmp(mode, "adopt")) { return adoption_check(); }
    struct app_args a = {0};
    const char *path = "/boot/SPIN.ELF";
    a.count = 1;
    do {
        a.bytes[a.used++] = *path;
    } while (*path++);
    if (uos_spawn(&a, 30) < 0) { return 1; }
    uos_puts("Parent exits with live child; kernel must cancel and collect it.\n");
    return 0;
}
