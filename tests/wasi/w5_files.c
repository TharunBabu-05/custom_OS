#include "wasi.h"
void _start(void)
{
    int dir = preopen("/work"), fd;
    static const char text[] = "line one\nline two\n";
    static char back[64];
    if (dir < 0 || open_file(dir, "notes.txt", O_CREAT | O_TRUNC, &fd)) { proc_exit(1); }
    wasi_iovec w = {text, sizeof(text) - 1};
    u32 done = 0;
    u64 position = 1;
    if (fd_write(fd, &w, 1, &done) || done != sizeof(text) - 1 || fd_seek(fd, 0, 0, &position) || position) {
        proc_exit(2);
    }
    wasi_iovec r = {back, sizeof(back)};
    if (fd_read(fd, &r, 1, &done) || done != sizeof(text) - 1 || !same(back, text, done)) { proc_exit(3); }
    u8 stat[64];
    if (fd_tell(fd, &position) || position != done || fd_filestat_get(fd, stat) || stat[16] != 4 || stat[32] != done) {
        proc_exit(4);
    }
    if (fd_seek(fd, -9, 2, &position) || position != 9 || fd_read(fd, &r, 1, &done) || !same(back, "line two\n", 9)) {
        proc_exit(5);
    }
    if (fd_close(fd) || path_unlink_file(dir, "notes.txt", 9)) { proc_exit(6); }
    put("files ok bytes=");
    putn(sizeof(text) - 1);
    put("\n");
    proc_exit(0);
}
