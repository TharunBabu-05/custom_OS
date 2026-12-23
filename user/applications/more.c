#include "text_io.h"

enum { DEFAULT_COLUMNS = 80, DEFAULT_ROWS = 24 };
struct pager {
    unsigned width, page_rows, budget, used;
    char row[DEFAULT_COLUMNS + 1];
};

/* 1 continues, 0 quits, and -1 reports a terminal or output failure. */
static int emit_row(struct pager *p)
{
    if (!p->budget) {
        uos_puts("--More-- Space page, Enter line, q quit\n");
        for (;;) {
            int64_t key = uos_readkey(UOS_KEY_TIMEOUT_MAX_MS);
            if (key == UOS_ETIMEDOUT) { continue; }
            if (key < 0) { return -1; }
            if (key == 'q' || key == 'Q' || key == 4) { return 0; }
            if (key == ' ' || key == '\n' || key == UOS_KEY_DOWN) {
                p->budget = key == ' ' ? p->page_rows : 1;
                break;
            }
        }
    }
    p->row[p->used++] = '\n';
    if (!text_write(p->row, p->used)) { return -1; }
    p->used = 0;
    --p->budget;
    return 1;
}

static int page_file(uint64_t handle, struct pager *p)
{
    unsigned char buffer[256];
    for (;;) {
        int64_t count = uos_read(handle, buffer, sizeof(buffer));
        if (count < 0) { return -1; }
        if (!count) { return p->used ? emit_row(p) : 1; }
        for (int64_t i = 0; i < count; ++i) {
            unsigned char c = buffer[i];
            if (c == '\r') { continue; }
            if (p->used == p->width || c == '\n') {
                int result = emit_row(p);
                if (result <= 0) { return result; }
                if (c == '\n') { continue; }
            }
            if (c == '\t') {
                unsigned end = (p->used + 8) & ~7u;
                if (end > p->width) { end = p->width; }
                while (p->used < end) { p->row[p->used++] = ' '; }
            } else {
                p->row[p->used++] = (char)(c >= 32 && c <= 126 ? c : '.');
            }
        }
    }
}

int app_main(void)
{
    int64_t argc = uos_argc();
    unsigned rows = 0, path_arg = 1;
    char option[12], path[256];
    if (argc == 4 && uos_arg(1, option, sizeof(option)) > 0 && text_equal(option, "-n") &&
        uos_arg(2, option, sizeof(option)) > 0 && text_count(option, DEFAULT_ROWS - 2, &rows) && rows) {
        path_arg = 3;
    }
    if (argc != path_arg + 1 || uos_arg(path_arg, path, sizeof(path)) <= 0) {
        uos_puts("Usage: more [-n ROWS] PATH\n");
        return 2;
    }
    struct uos_terminal_info info;
    if (uos_terminal_info(&info) || (info.flags & UOS_TERMINAL_OUTPUT_FILE)) {
        uos_puts("more: requires an interactive terminal\n");
        return 1;
    }
    unsigned height = info.rows < DEFAULT_ROWS ? info.rows : DEFAULT_ROWS;
    unsigned available = height > 2 ? height - 2 : 1;
    if (!rows || rows > available) { rows = available; }
    struct pager pager = {
        .width = info.columns < DEFAULT_COLUMNS ? info.columns : DEFAULT_COLUMNS, .page_rows = rows, .budget = rows};
    if (!pager.width) { return 1; }
    int64_t handle = uos_open(path, UOS_READ);
    if (handle < 0) {
        uos_puts("more: cannot open file\n");
        return 1;
    }
    int result = page_file((uint64_t)handle, &pager);
    if (uos_close((uint64_t)handle) || result < 0) {
        uos_puts("more: I/O failed\n");
        return 1;
    }
    return 0;
}
