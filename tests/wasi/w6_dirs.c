#include "wasi.h"
void _start(void)
{
    int dir = preopen("/work"), fd, box;
    if (dir < 0 || path_create_directory(dir, "box", 3)) { proc_exit(1); }
    static const char *const names[] = {"box/a", "box/b", "box/c"};
    for (int i = 0; i < 3; ++i) {
        if (open_file(dir, names[i], O_CREAT, &fd) || fd_close(fd)) { proc_exit(2); }
    }
    if (path_open(dir, 0, "box", 3, O_DIRECTORY, 0, 0, 0, &box)) { proc_exit(3); }
    static u8 buffer[512];
    u32 used = 0, entries = 0;
    if (fd_readdir(box, buffer, sizeof(buffer), 0, &used)) { proc_exit(4); }
    for (u32 at = 0; at + 24 <= used;) {
        u32 n = buffer[at + 16] | (u32)buffer[at + 17] << 8;
        char first = (char)buffer[at + 24];
        entries += (first == 'a' || first == 'b' || first == 'c') && n == 1;
        at += 24 + n;
    }
    u8 stat[64];
    if (fd_close(box) || path_rename(dir, "box/c", 5, dir, "box/d", 5) || path_filestat_get(dir, 0, "box/d", 5, stat) ||
        stat[16] != 4 || !path_filestat_get(dir, 0, "box/c", 5, stat)) {
        proc_exit(5);
    }
    if (path_unlink_file(dir, "box/a", 5) || path_unlink_file(dir, "box/b", 5) || path_unlink_file(dir, "box/d", 5) ||
        path_remove_directory(dir, "box", 3)) {
        proc_exit(6);
    }
    put("dirs ok entries=");
    putn(entries);
    put("\n");
    proc_exit(entries == 3 ? 0 : 7);
}
