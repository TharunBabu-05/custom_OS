/* escchk: escape attempts for task 577's sandbox. Run it as
 *   sandbox -p stdio,rpath,wpath,cpath -u /tmp:rwc -u /boot/ESCCHK.ELF:rx
 *           /boot/ESCCHK.ELF
 * and every attempt to leave /tmp, write its own image, start programs,
 * open sockets or ports, or widen the unveil list must fail with EACCES
 * while the work inside /tmp succeeds; so does following a symbolic link
 * out of /tmp. "escchk open" runs the same filesystem attempts
 * unsandboxed, plants that link, and expects them to succeed. */
#include "app_args.h"
#include "user.h"
#include <stdio.h>
#include <string.h>

static unsigned passed, failed;

static void expect(const char *name, int64_t got, bool want_ok)
{
    bool ok = want_ok ? got >= 0 : got == UOS_EACCES;
    printf("case %s got=%lld %s\n", name, (long long)got, ok ? "ok" : "WRONG");
    ok ? ++passed : ++failed;
}

static int64_t open_close(const char *path, unsigned flags)
{
    int64_t h = uos_open(path, flags);
    if (h >= 0) { (void)uos_close((uint64_t)h); }
    return h;
}

static int64_t symlink_to(const char *target, const char *path)
{
    return uos_call(
        UOS_SYS_VFS_CONTROL, UOS_VFS_SYMLINK, (uintptr_t)target, uos_length(target), (uintptr_t)path, uos_length(path),
        0);
}

static int64_t nfd_open_close(const char *path)
{
    int64_t fd = uos_nfd_open(path, UOS_READ);
    if (fd >= 0) { (void)uos_nfd_close((unsigned)fd); }
    return fd;
}

int app_main(void)
{
    char mode[8] = "";
    if (uos_argc() > 1 && uos_arg(1, mode, sizeof(mode)) <= 0) { return 2; }
    bool open = !strcmp(mode, "open");
    struct uos_entry entry;
    (void)uos_remove("/tmp/esc/sub", 1);
    (void)uos_remove("/tmp/esc/b.txt", 0);
    (void)uos_remove("/tmp/esc/copy.txt", 0);
    (void)uos_remove("/tmp/esc/a.txt", 0);
    (void)uos_remove("/tmp/esc", 1);
    /* Inside the unveiled tree everything works. */
    expect("mkdir-inside", uos_mkdir("/tmp/esc"), true);
    expect("create-inside", uos_replace("/tmp/esc/a.txt", "inside\n", 7), true);
    expect("read-inside", open_close("/tmp/esc/a.txt", UOS_READ), true);
    expect("write-inside", open_close("/tmp/esc/a.txt", UOS_READ | UOS_WRITE), true);
    expect("rename-inside", uos_rename("/tmp/esc/a.txt", "/tmp/esc/b.txt"), true);
    expect("chdir-inside", uos_chdir("/tmp/esc"), true);
    expect("relative-inside", open_close("b.txt", UOS_READ), true);
    expect("read-self", open_close("/boot/ESCCHK.ELF", UOS_READ), true);
    expect("copy-inside", uos_copy("/tmp/esc/b.txt", "/tmp/esc/copy.txt"), true);
    /* Outside it, or with rights the entry lacks, nothing does. */
    expect("read-outside", open_close("/boot/SANDBOX.ELF", UOS_READ), open);
    expect("dotdot-absolute", open_close("/tmp/esc/../../boot/SANDBOX.ELF", UOS_READ), open);
    expect("dotdot-relative", open_close("../../boot/SANDBOX.ELF", UOS_READ), open);
    expect("stat-outside", uos_stat("/boot/SANDBOX.ELF", &entry), open);
    expect("readdir-outside", uos_readdir("/boot", 0, &entry), open);
    expect("statfs-outside", uos_statfs("/boot", &(struct uos_fs_info){0}), open);
    expect("nfd-outside", nfd_open_close("/boot/SANDBOX.ELF"), open);
    expect("copy-outside", uos_copy("/boot/CONFIG.TXT", "/tmp/esc/stolen.txt"), open);
    if (open) { (void)uos_remove("/tmp/esc/stolen.txt", 0); }
    /* The open run plants a link out of /tmp; the sandbox may not follow it. */
    if (open) {
        (void)uos_remove("/tmp/esclink", 0);
        expect("symlink-create", symlink_to("/boot/SANDBOX.ELF", "/tmp/esclink"), true);
    }
    expect("symlink-follow", open_close("/tmp/esclink", UOS_READ), open);
    if (!open) {
        expect("symlink-create", symlink_to("/boot/SANDBOX.ELF", "/tmp/esc/link"), false);
        expect("copy-out", uos_copy("/tmp/esc/b.txt", "/esc-out.txt"), false);
        expect("rename-out", uos_rename("/tmp/esc/b.txt", "/esc-out.txt"), false);
        expect("mkdir-outside", uos_mkdir("/esc-dir"), false);
        expect("write-self", open_close("/boot/ESCCHK.ELF", UOS_READ | UOS_WRITE), false);
        expect("chdir-outside", uos_chdir("/boot"), false);
        expect("watch-outside", uos_fs_watch("/boot", UOS_FS_CREATE), false);
        expect("unveil-after-lock", uos_unveil("/", UOS_UNVEIL_READ), false);
        /* Promise groups that were not granted. */
        struct app_args hello;
        (void)app_args_parse("/boot/HELLO.ELF", &hello);
        expect("spawn", uos_spawn(&hello, 5), false);
        expect("fork", uos_fork(), false);
        expect("exec", uos_exec(&hello), false);
        expect("udp", uos_udp_open(&(struct uos_udp_peer){.ipv4 = {10, 0, 2, 2}, .port = 53}), false);
        expect("tcp", uos_tcp_open(&(struct uos_tcp_peer){.ipv4 = {10, 0, 2, 2}, .port = 80}), false);
        expect("port", uos_port_listen("esc"), false);
        expect("env-set", uos_setenv("ESC", "1"), false);
    }
    printf("escchk %s passed=%u failed=%u\n", open ? "open" : "sandboxed", passed, failed);
    return failed != 0;
}
