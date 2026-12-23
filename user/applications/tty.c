#include "text_io.h"

static int raw_check(void)
{
    int64_t mode = uos_terminal_mode();
    if (mode < 0) { return 1; }
    for (unsigned i = 0; uos_terminal_set_mode(0); ++i) {
        if (i == 20 || uos_sleep_ms(10)) { return 1; }
    }
    char line[8];
    bool good = uos_terminal_mode() == 0 && uos_readline(line, sizeof(line)) == UOS_ENOTTY;
    uos_puts("Send Ctrl+C, then Left.\n");
    good = good && uos_readkey(3000) == 3 && uos_readkey(3000) == UOS_KEY_LEFT;
    good = uos_terminal_set_mode((unsigned)mode) == 0 && good;
    if (good) { uos_puts("PASS: raw control key, ANSI navigation and terminal mode restoration.\n"); }
    return good ? 0 : 1;
}

int app_main(void)
{
    struct uos_terminal_info info;
    if (uos_terminal_info(&info)) {
        uos_puts("tty: no interactive terminal\n");
        return 1;
    }
    char action[12];
    int64_t argc = uos_argc();
    if (argc == 1) {
        uos_puts("Terminal ");
        text_unsigned(info.columns);
        uos_puts("x");
        text_unsigned(info.rows);
        uos_puts(
            info.flags & UOS_TERMINAL_PTY               ? " pseudo-terminal\n"
                : info.flags & UOS_TERMINAL_FRAMEBUFFER ? " framebuffer and UART\n"
                                                        : " UART defaults\n");
        return 0;
    }
    if (uos_arg(1, action, sizeof(action)) > 0) {
        if (argc == 2 && text_equal(action, "raw-check")) { return raw_check(); }
        if (argc == 2 && text_equal(action, "clear")) {
            if (!(info.flags & UOS_TERMINAL_OUTPUT_FILE)) {
                /* A freshly spawned child can run before its parent waits. */
                for (unsigned i = 0; i < 20; ++i) {
                    if (!uos_terminal_clear()) { return 0; }
                    if (uos_sleep_ms(10)) { break; }
                }
            }
            uos_puts("tty: screen clear requires the foreground terminal\n");
            return 1;
        }
        if ((argc == 2 || argc == 3) && text_equal(action, "key")) {
            if (info.flags & UOS_TERMINAL_OUTPUT_FILE) {
                uos_puts("tty: key prompt requires terminal output\n");
                return 1;
            }
            unsigned timeout = 10000;
            if (argc == 3 &&
                (uos_arg(2, action, sizeof(action)) <= 0 || !text_count(action, UOS_KEY_TIMEOUT_MAX_MS, &timeout))) {
                uos_puts("tty: timeout must be 0..30000 ms\n");
                return 2;
            }
            if (timeout) { uos_puts("Press a key.\n"); }
            int64_t key = uos_readkey(timeout);
            if (key == UOS_EAGAIN || key == UOS_ETIMEDOUT) {
                uos_puts(key == UOS_EAGAIN ? "No key waiting.\n" : "Key read timed out.\n");
                return 1;
            }
            if (key < 0) {
                uos_puts("tty: key read failed\n");
                return 1;
            }
            uos_puts("Key code ");
            text_unsigned((unsigned)key);
            uos_puts("\n");
            return 0;
        }
    }
    uos_puts("Usage: tty | tty clear | tty key [MILLISECONDS] | tty raw-check\n");
    return 2;
}
