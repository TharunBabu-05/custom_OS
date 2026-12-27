#include "libc.h"
#include "text_io.h"

static bool draw(const struct uos_cpu_time *previous, const struct uos_cpu_time *now, unsigned columns, unsigned rows)
{
    if (uos_puts("\033[HOurOS top   q quit\033[K\r\n") < 0) { return false; }
    uint64_t elapsed = now->elapsed - previous->elapsed;
    unsigned lines = 1, column = 0;
    for (unsigned i = 0; i < 4; ++i) {
        if (!(now->online & (1u << i))) { continue; }
        uint64_t used = now->user[i] - previous->user[i];
        unsigned percent = elapsed ? (used >= elapsed ? 100 : (unsigned)(used * 100 / elapsed)) : 0;
        if (column && column + 17 >= columns) {
            if (uos_puts("\033[K\r\n") < 0) { return false; }
            ++lines;
            column = 0;
        }
        if (printf("CPU %u  EL0 %3u%%  ", i, percent) < 0) { return false; }
        column += 17;
    }
    struct uos_system_stats memory;
    if (uos_system_stats(&memory) ||
        printf(
            "\033[K\r\nMemory %llu/%llu pages  heap %u pages\033[K\r\n"
            "PID  PPID  PGID  SID  STATE  CPU_MS  PAGES  PROGRAM\033[K\r\n",
            (unsigned long long)memory.allocated_pages, (unsigned long long)memory.managed_pages,
            memory.heap_pages) < 0) {
        return false;
    }
    struct uos_process_page page;
    uint64_t cursor = 0;
    lines += 3;
    do {
        if (uos_processes_page(&page, cursor) || page.count > UOS_PROCESS_PAGE_MAX) { return false; }
        for (unsigned i = 0; i < page.count && lines < rows - 1; ++i, ++lines) {
            const struct uos_process_entry *p = &page.entries[i].process;
            /* Task 574: group, session and CPU time; "-" once a process is gone. */
            struct uos_job_info job;
            int width = (int)(columns > 44 ? columns - 44 : 1), shown;
            if (!uos_job_info(p->pid, &job)) {
                shown = printf(
                    "%llu  %llu  %llu  %llu  %u  %llu  %llu  %.*s\033[K\r\n", (unsigned long long)p->pid,
                    (unsigned long long)p->parent_pid, (unsigned long long)job.pgid, (unsigned long long)job.sid,
                    p->state, (unsigned long long)((job.user_us + job.system_us) / 1000),
                    (unsigned long long)p->heap_pages, width, p->path);
            } else {
                shown = printf(
                    "%llu  %llu  -  -  %u  -  %llu  %.*s\033[K\r\n", (unsigned long long)p->pid,
                    (unsigned long long)p->parent_pid, p->state, (unsigned long long)p->heap_pages, width, p->path);
            }
            if (shown < 0) { return false; }
        }
        cursor = page.next_cursor;
    } while (cursor && lines < rows - 1);
    return uos_puts("\033[J") >= 0;
}
int app_main(void)
{
    struct uos_terminal_info info;
    struct uos_cpu_time current, previous;
    int64_t mode = uos_terminal_mode();
    if (mode < 0 || uos_terminal_info(&info) || info.columns < 32 || info.rows < 8 ||
        info.flags & UOS_TERMINAL_OUTPUT_FILE || uos_cpu_time(&previous)) {
        return 1;
    }
    for (unsigned i = 0; uos_terminal_set_mode(UOS_TTY_ISIG); ++i) {
        if (i == 20 || uos_sleep_ms(10)) { return 1; }
    }
    (void)uos_terminal_clear();
    int result = 1;
    while (!uos_cpu_time(&current) && draw(&previous, &current, info.columns, info.rows)) {
        previous = current;
        int64_t key = uos_readkey(1000);
        if (key == 'q' || key == 'Q') {
            result = 0;
            break;
        }
        if (key < 0 && key != UOS_ETIMEDOUT) { break; }
    }
    (void)uos_terminal_clear();
    return uos_terminal_set_mode((unsigned)mode) ? 1 : result;
}
