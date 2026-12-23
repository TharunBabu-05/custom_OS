#include "text_io.h"
#include <string.h>

static bool read_exact(int fd, const void *expected, unsigned bytes)
{
    unsigned char input[32];
    unsigned at = 0;
    while (at < bytes && bytes <= sizeof(input)) {
        struct uos_poll_fd event = {.fd = fd, .events = UOS_EVENT_READ};
        if (uos_poll(&event, 1, 2000) <= 0) { return false; }
        int64_t n = uos_nfd_read((unsigned)fd, input + at, bytes - at);
        if (n <= 0) { return false; }
        at += (unsigned)n;
    }
    return at == bytes && !memcmp(input, expected, bytes);
}
int app_main(void)
{
    int64_t master = uos_nfd_open("/dev/ptmx", UOS_READ | UOS_WRITE | UOS_CLOEXEC);
    if (master < 0) { return 1; }
    int64_t slave = uos_ioctl((unsigned)master, UOS_IOCTL_PTY_PEER, NULL, 0);
    char one;
    if (slave < 0 || uos_ioctl((unsigned)master, UOS_IOCTL_PTY_PEER, NULL, 0) != UOS_EBUSY ||
        uos_ioctl((unsigned)slave, UOS_IOCTL_TTY_MODE, NULL, 0) != UOS_TTY_DEFAULT ||
        uos_nfd_write(
            (unsigned)master,
            "ab\x7f"
            "c",
            4) != 4 ||
        uos_nfd_read((unsigned)slave, &one, 1) != UOS_EAGAIN || uos_nfd_write((unsigned)master, "\r", 1) != 1 ||
        !read_exact((int)slave, "ac\n", 3) || !read_exact((int)master, "ab\b \bc\r\n", 8) ||
        uos_ioctl((unsigned)slave, UOS_IOCTL_TTY_SET_MODE, NULL, 0) ||
        uos_nfd_write((unsigned)master, "\003\xc2\xa3", 3) != 3 || !read_exact((int)slave, "\003\xc2\xa3", 3)) {
        return 2;
    }
    int64_t child = uos_fork();
    if (child < 0) { return 3; }
    if (!child) {
        (void)uos_nfd_close((unsigned)master);
        if (uos_nfd_dup2((unsigned)slave, 0, 0) || uos_nfd_write((unsigned)slave, "R", 1) != 1 ||
            uos_call2(UOS_SYS_SIGNAL_WAIT, 3000, 0) != UOS_SIGWINCH) {
            return 4;
        }
        struct uos_terminal_info info;
        return uos_terminal_info(&info) || info.columns != 91 || info.rows != 37 || !(info.flags & UOS_TERMINAL_PTY) ||
                uos_nfd_write((unsigned)slave, "S", 1) != 1
            ? 5
            : 0;
    }
    (void)uos_nfd_close((unsigned)slave);
    struct uos_tty_size resize = {91, 37};
    if (!read_exact((int)master, "R", 1) || uos_sleep_ms(40) ||
        uos_ioctl((unsigned)master, UOS_IOCTL_PTY_RESIZE, &resize, sizeof(resize)) ||
        !read_exact((int)master, "S", 1) || uos_wait((uint64_t)child)) {
        return 6;
    }
    (void)uos_nfd_close((unsigned)master);
    uos_puts("PASS: ptmx, canonical input, raw bytes, echo, and SIGWINCH.\n");
    return 0;
}
