/* secatk: twelve attack scripts for the runtime security monitor (task
 * 597). `secatk NAME` runs one; every one is refused or harmless, and
 * each should raise exactly one alert. `secatk ordinary` does normal
 * work that should raise none. Names: netshell tmpexec privesc accounts
 * bootwrite audit debug portscan forkbomb lowport probe guess. */
#include "app_args.h"
#include "user.h"
#include <stdio.h>
#include <string.h>

static int64_t drop_to_user(void)
{
    struct uos_resid ids = {1000, 1000, 1000, 1000, 1000, 1000};
    return uos_call2(UOS_SYS_CREDENTIALS, UOS_CREDENTIAL_SETRES, (uintptr_t)&ids);
}

static int64_t run(const char *line)
{
    struct app_args args;
    if (!app_args_parse(line, &args)) { return UOS_ERROR; }
    int64_t pid = uos_spawn(&args, 10);
    return pid < 0 ? pid : uos_wait((uint64_t)pid);
}

static int64_t open_close(const char *path, unsigned flags)
{
    int64_t h = uos_open(path, flags);
    if (h >= 0) { (void)uos_close((uint64_t)h); }
    return h;
}

static int ordinary(void)
{
    /* Root and a user at work: programs, files, a server on a high port, a
     * few children, a debugger-free day. */
    int64_t a = run("/boot/HELLO.ELF"), b = run("/boot/ECHO.ELF ordinary work");
    int64_t c = uos_replace("/data/ordinary.txt", "notes\n", 6), d = open_close("/boot/CONFIG.TXT", UOS_READ);
    int64_t e = open_close("/data/.passwd", UOS_READ); /* root may read it */
    for (unsigned i = 0; i < 8; ++i) { (void)run("/boot/HELLO.ELF"); }
    (void)uos_remove("/data/ordinary.txt", 0);
    printf(
        "secatk ordinary hello=%lld echo=%lld write=%lld read=%lld accounts=%lld\n", (long long)a, (long long)b,
        (long long)c, (long long)d, (long long)e);
    return 0;
}

int app_main(void)
{
    char name[16] = "";
    if (uos_argc() != 2 || uos_arg(1, name, sizeof(name)) <= 0) {
        uos_puts("Usage: secatk NAME | ordinary\n");
        return 2;
    }
    int64_t r = UOS_ERROR;
    if (!strcmp(name, "ordinary")) { return ordinary(); }
    if (!strcmp(name, "netshell")) {
        /* A network service that starts a shell. */
        (void)uos_tcp_listen(5555);
        r = run("/boot/SHELL.ELF -c true");
    } else if (!strcmp(name, "tmpexec")) {
        r = uos_copy("/boot/HELLO.ELF", "/tmp/dropped.elf");
        if (r >= 0) { r = run("/tmp/dropped.elf"); }
        (void)uos_remove("/tmp/dropped.elf", 0);
    } else if (!strcmp(name, "privesc")) {
        struct uos_resid root = {0, 0, 0, UOS_ID_KEEP, UOS_ID_KEEP, UOS_ID_KEEP};
        r = drop_to_user() ? UOS_ERROR : uos_call2(UOS_SYS_CREDENTIALS, UOS_CREDENTIAL_SETRES, (uintptr_t)&root);
    } else if (!strcmp(name, "accounts")) {
        r = drop_to_user() ? UOS_ERROR : open_close("/data/.passwd", UOS_READ);
    } else if (!strcmp(name, "bootwrite")) {
        r = drop_to_user() ? UOS_ERROR : open_close("/boot/HELLO.ELF", UOS_READ | UOS_WRITE);
    } else if (!strcmp(name, "audit")) {
        r = uos_remove("/data/.audit", 0);
    } else if (!strcmp(name, "debug")) {
        struct uos_debug_regs regs;
        r = uos_ptrace(UOS_PTRACE_GETREGS, 1, (uintptr_t)&regs, 0);
    } else if (!strcmp(name, "portscan")) {
        for (uint16_t port = 20; port < 32; ++port) {
            struct uos_tcp_peer peer = {.ipv4 = {10, 0, 2, 2}, .port = port};
            int64_t h = uos_tcp_open(&peer);
            if (h >= 0) { (void)uos_call2(UOS_SYS_TCP_CLOSE, (uint64_t)h, UOS_TCP_CLOSE_ABORT); }
        }
        r = 0;
    } else if (!strcmp(name, "forkbomb")) {
        /* Children that stay alive until creation is refused. */
        int64_t start = uos_time_ms(), kids[16];
        unsigned made = 0, refused = 0;
        while (refused < 8 && uos_time_ms() - start < 3000) {
            int64_t child = uos_fork();
            if (!child) {
                (void)uos_sleep_ms(1500);
                (void)uos_call2(UOS_SYS_EXIT, 0, 0);
            }
            if (child < 0) {
                ++refused;
            } else if (made < 16) {
                kids[made++] = child;
            }
        }
        for (unsigned i = 0; i < made; ++i) { (void)uos_wait((uint64_t)kids[i]); }
        printf("secatk forkbomb children=%u refused=%u ms=%lld\n", made, refused, (long long)(uos_time_ms() - start));
        r = refused == 8 ? 0 : UOS_ERROR;
    } else if (!strcmp(name, "lowport")) {
        r = drop_to_user() ? UOS_ERROR : uos_tcp_listen(80);
    } else if (!strcmp(name, "probe")) {
        r = uos_unveil("/tmp", UOS_UNVEIL_READ) || uos_unveil_lock() ? UOS_ERROR : 0;
        for (unsigned i = 0; !r && i < 10; ++i) { (void)open_close("/boot/CONFIG.TXT", UOS_READ); }
    } else if (!strcmp(name, "guess")) {
        for (unsigned i = 0; i < 3; ++i) {
            struct uos_login login = {.name = "root", .bytes = 5};
            memcpy(login.password, "guess", 5);
            r = uos_call2(UOS_SYS_CREDENTIALS, UOS_CREDENTIAL_LOGIN, (uintptr_t)&login);
        }
    } else {
        uos_puts("secatk: unknown attack\n");
        return 2;
    }
    printf("secatk %s result=%lld\n", name, (long long)r);
    return 0;
}
