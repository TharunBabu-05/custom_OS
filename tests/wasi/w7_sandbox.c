#include "wasi.h"
void _start(void)
{
    int dir = preopen("/work"), fd;
    u8 prestat[8];
    int escape = open_file(dir, "../escape", O_CREAT, &fd);
    int absolute = open_file(dir, "/boot/HELLO.ELF", 0, &fd);
    int deep = open_file(dir, "a/../../x", O_CREAT, &fd);
    int unopened = open_file(9, "x", O_CREAT, &fd);
    int stdio = open_file(1, "x", O_CREAT, &fd);
    int others = fd_prestat_get(dir + 1, prestat);
    if (dir < 0 || escape != ENOTCAPABLE || absolute != ENOTCAPABLE || deep != ENOTCAPABLE || unopened != EBADF ||
        stdio != EBADF || others != EBADF) {
        put("sandbox breached\n");
        proc_exit(1);
    }
    put("sandbox ok refused=6\n");
    proc_exit(0);
}
