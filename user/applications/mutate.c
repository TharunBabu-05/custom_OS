#include "user.h"

static int refused(const char *what, int64_t got, int code)
{
    char text[24];
    unsigned n = sizeof(text) - 1;
    uint64_t v = got < 0 ? (uint64_t)-got : (uint64_t)got;
    text[n] = 0;
    do {
        text[--n] = (char)('0' + v % 10);
        v /= 10;
    } while (v && n > 1);
    if (got < 0) { text[--n] = '-'; }
    uos_puts(what);
    uos_puts(" of an open file: unexpected result ");
    uos_puts(text + n);
    uos_puts("\n");
    return code;
}

int app_main(void)
{
    const char *dir = "/tmp/.user-fs", *file = "/tmp/.user-fs/note";
    struct uos_entry e;
    char b[8];
    if (uos_stat(dir, &e) != UOS_ERROR) {
        uos_puts("mutation test needs absent /tmp/.user-fs\n");
        return 1;
    }
    if (uos_mkdir(dir) || uos_replace(file, "abcdef", 6) != 6) { return 2; }
    int64_t h = uos_open(file, UOS_READ);
    if (h < 0) { return 3; }
    /* An open file is leased against replacement. Removing it unlinks the
     * name as POSIX does: the open handle keeps reading the old contents. */
    int64_t got = uos_replace(file, "x", 1);
    if (got != UOS_ERROR) { return refused("replace", got, 4); }
    if ((got = uos_remove(file, 0)) != 0) { return refused("remove", got, 13); }
    if (uos_stat(file, &e) != UOS_ERROR) { return 16; }
    if (uos_read((uint64_t)h, b, 6) != 6 || b[0] != 'a' || b[5] != 'f') { return 14; }
    if (uos_close((uint64_t)h)) { return 15; }
    if (uos_replace(file, "abcdef", 6) != 6) { return 17; }
    if (uos_replace(file, (const void *)0, 1) != UOS_EFAULT || uos_stat(file, &e) || e.bytes != 6) { return 5; }
    if (uos_replace(file, "x", 1) != 1 || uos_stat(file, &e) || e.bytes != 1) { return 6; }
    if (uos_replace(file, "", 0) != 0 || uos_stat(file, &e) || e.bytes) { return 7; }
    if (uos_call(UOS_SYS_MKDIR, (uintptr_t)"a\0b", 3, 0, 0, 0, 0) != UOS_ERROR) { return 8; }
    if (uos_call(UOS_SYS_MKDIR, 0, 3, 0, 0, 0, 0) != UOS_EFAULT ||
        uos_call(UOS_SYS_REMOVE, (uintptr_t)file, uos_length(file), 2, 0, 0, 0) != UOS_ERROR ||
        uos_call(UOS_SYS_REPLACE, (uintptr_t)file, uos_length(file), (uintptr_t)b, UINT64_MAX, 0, 0) != UOS_ERROR) {
        return 9;
    }
    if (uos_replace("/boot/CONFIG.TXT", "broken", 6) != UOS_ERROR || uos_mkdir("/boot/new") != UOS_ERROR ||
        uos_remove("/boot/CONFIG.TXT", 0) != UOS_ERROR) {
        return 10;
    }
    if (uos_chdir(dir) || uos_remove(".", 1) != UOS_ERROR || uos_remove("..", 1) != UOS_ERROR || uos_chdir("/")) {
        return 11;
    }
    if (uos_remove(file, 0) || uos_remove(dir, 1)) { return 12; }
    uos_puts("PASS: EL0 mutation bounds, atomic replacement, leases, read-only boot and cwd protection.\n");
    return 0;
}
