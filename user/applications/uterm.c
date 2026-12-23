#include "gui_client.h"
#include "native_dev.h"

enum { COLUMNS = 8, ROWS = 4 };
static char lines[ROWS][COLUMNS + 1];
static unsigned row, column, escape;

static void record(unsigned char byte)
{
    if (escape) {
        escape = escape == 1 && byte == '[' ? 2 : escape == 2 && byte < 0x40 ? 2 : 0;
        return;
    }
    if (byte == 27) {
        escape = 1;
        return;
    }
    if (byte == '\r') {
        column = 0;
        return;
    }
    if (byte == '\b' || byte == 127) {
        if (column) { lines[row][--column] = 0; }
        return;
    }
    if (byte == '\n' || (byte >= 32 && byte <= 126 && column == COLUMNS)) {
        row = (row + 1) % ROWS;
        column = 0;
        memset(lines[row], 0, sizeof(lines[row]));
    }
    if (byte >= 32 && byte <= 126) { lines[row][column++] = (char)byte; }
}
int app_main(void)
{
    struct gui_client gui;
    int fds[2];
    if (!gui_open(&gui, "Terminal")) { return 1; }
    bool ok = false;
    if (uos_pty(fds, UOS_CLOEXEC)) { goto done; }
    int64_t child = uos_fork();
    if (!child) {
        struct app_args args = {0};
        bool ready = dev_args_add(&args, "/boot/SHELL.ELF") && dev_args_add(&args, "--stream");
        for (unsigned i = 0; i < 3 && ready; ++i) { ready = uos_nfd_dup2((unsigned)fds[1], i, 0) == i; }
        if (ready) { (void)uos_exec(&args); }
        (void)uos_call2(UOS_SYS_EXIT, 126, 0);
        for (;;) { (void)uos_yield(); }
    }
    (void)uos_nfd_close((unsigned)fds[1]);
    if (child > 0) {
        ok = true;
        for (;;) {
            unsigned char bytes[128];
            int64_t n = uos_nfd_read((unsigned)fds[0], bytes, sizeof(bytes));
            if (n == 0) { break; }
            if (n < 0 && n != UOS_EAGAIN) {
                ok = false;
                break;
            }
            if (n > 0) {
                for (int64_t i = 0; i < n; ++i) { record(bytes[i]); }
                memset(gui.pixels, 0, GUI_BYTES);
                for (unsigned i = 0; i < ROWS; ++i) {
                    gui_text(gui.pixels, 0, i * 8, lines[(row + i + 1) % ROWS], 0xffff);
                }
                if (!gui_present(&gui, (struct ui_rect){0, 0, GUI_WIDTH, GUI_HEIGHT})) {
                    ok = false;
                    break;
                }
            }
            struct canvas_input event;
            if (gui_next(&gui, &event, 20) && event.kind == CANVAS_KEY) {
                if (event.key == 29 || event.key == CANVAS_CLOSE) { break; }
                if (event.key == CANVAS_PASTE || event.key == CANVAS_COPY) {
                    char text[GUI_CLIPBOARD_BYTES] = {0};
                    bool copy = event.key == CANVAS_COPY;
                    if (copy) { memcpy(text, lines[row], sizeof(lines[row])); }
                    if (gui_clipboard(&gui, text, copy) && !copy) {
                        (void)uos_nfd_write((unsigned)fds[0], text, strlen(text));
                    }
                    continue;
                }
                unsigned char key = (unsigned char)event.key;
                if (event.key > 0 && event.key < 128) { (void)uos_nfd_write((unsigned)fds[0], &key, 1); }
            }
            struct uos_child_info info;
            if (!uos_child_poll((uint64_t)child, &info) && info.finished) {
                (void)uos_wait((uint64_t)child);
                break;
            }
        }
    }
    (void)uos_nfd_close((unsigned)fds[0]);
done:
    gui_close(&gui);
    return ok ? 0 : 1;
}
