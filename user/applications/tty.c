#include "text_io.h"

int app_main(void)
{
    struct uos_terminal_info info;
    if (uos_terminal_info(&info)) { uos_puts("tty: no interactive terminal\n");return 1; }
    char action[12];
    int64_t argc=uos_argc();
    if (argc==1) {
        uos_puts("Terminal ");text_unsigned(info.columns);uos_puts("x");text_unsigned(info.rows);
        uos_puts(info.flags&UOS_TERMINAL_FRAMEBUFFER ? " framebuffer and UART\n" : " UART defaults\n");
        return 0;
    }
    if (uos_arg(1,action,sizeof(action))>0) {
        if (argc==2 && text_equal(action,"clear")) {
            if (!(info.flags&UOS_TERMINAL_OUTPUT_FILE)) {
                /* A freshly spawned child can run before its parent waits. */
                for (unsigned i=0;i<20;++i) {
                    if (!uos_terminal_clear()) { return 0; }
                    if (uos_sleep_ms(10)) { break; }
                }
            }
            uos_puts("tty: screen clear requires the foreground terminal\n");return 1;
        }
        if ((argc==2 || argc==3) && text_equal(action,"key")) {
            if (info.flags&UOS_TERMINAL_OUTPUT_FILE) { uos_puts("tty: key prompt requires terminal output\n");return 1; }
            unsigned timeout=10000;
            if (argc==3 && (uos_arg(2,action,sizeof(action))<=0 || !text_count(action,UOS_KEY_TIMEOUT_MAX_MS,&timeout))) {
                uos_puts("tty: timeout must be 0..30000 ms\n");return 2;
            }
            if (timeout) { uos_puts("Press a key.\n"); }
            int64_t key=uos_readkey(timeout);
            if (key==UOS_EAGAIN || key==UOS_ETIMEDOUT) {
                uos_puts(key==UOS_EAGAIN ? "No key waiting.\n" : "Key read timed out.\n");
                return 1;
            }
            if (key<0) { uos_puts("tty: key read failed\n");return 1; }
            uos_puts("Key code ");text_unsigned((unsigned)key);uos_puts("\n");
            return 0;
        }
    }
    uos_puts("Usage: tty | tty clear | tty key [MILLISECONDS]\n");
    return 2;
}
