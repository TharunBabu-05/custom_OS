#include "user.h"

static unsigned login_release;

static int login_sibling(void *argument)
{
    (void)argument;
    while (!__atomic_load_n(&login_release, __ATOMIC_ACQUIRE)) { (void)uos_sleep_ms(10); }
    return 0;
}

static int login_isolation(void)
{
    const struct uos_login login = {.name = "alice", .password = "initial-alice", .bytes = 13};
    struct uos_credentials current;
    int64_t sibling = uos_thread_create(login_sibling, NULL, 0);
    if (sibling <= 0) { return 20; }
    int64_t denied = uos_call2(UOS_SYS_CREDENTIALS, UOS_CREDENTIAL_LOGIN, (uintptr_t)&login);
    __atomic_store_n(&login_release, 1, __ATOMIC_RELEASE);
    if (uos_thread_join((uint64_t)sibling) || denied != UOS_EACCES ||
        uos_call2(UOS_SYS_CREDENTIALS, UOS_CREDENTIAL_INFO, (uintptr_t)&current) || current.uid != 0) {
        return 21;
    }
    if (uos_call2(UOS_SYS_CREDENTIALS, UOS_CREDENTIAL_LOGIN, (uintptr_t)&login) ||
        uos_call2(UOS_SYS_CREDENTIALS, UOS_CREDENTIAL_INFO, (uintptr_t)&current) || current.uid != 1001) {
        return 22;
    }
    uos_puts("PASS: login refused while sibling thread lived and succeeded after join.\n");
    return 0;
}

int app_main(void)
{
    char mode[16];
    if (uos_arg(1, mode, sizeof(mode)) <= 0) { return 2; }
    if (mode[0] == 'l') { return login_isolation(); }
    if (mode[0] == 'e' || mode[0] == 'r') {
        struct uos_key_spec key = {.name = "no-entropy", .type = UOS_KEY_P256, .scope = UOS_KEY_PROCESS};
        unsigned char sample[32] = {0};
        if (mode[0] == 'r') { (void)uos_random(sample, sizeof(sample)); }
        if (uos_random(sample, sizeof(sample)) != UOS_ENORANDOM ||
            uos_call2(UOS_SYS_KEYCTL, UOS_KEY_GENERATE, (uintptr_t)&key) != UOS_EAGAIN ||
            uos_key_find(key.name) != UOS_ENOENT) {
            return 10;
        }
        uos_puts("PASS: unavailable entropy refused random data and key generation.\n");
        return 0;
    }
    if (mode[0] == 'k') {
        struct uos_key_spec key = {.name = "crash-key", .type = UOS_KEY_HMAC, .scope = UOS_KEY_PROCESS, .secret = {3}};
        if (uos_call2(UOS_SYS_KEYCTL, UOS_KEY_IMPORT, (uintptr_t)&key) <= 0) { return 3; }
        *(volatile unsigned char *)(uintptr_t)0x1000 = 7;
        return 4;
    }
    bool allowed = mode[0] == 'a';
    unsigned char byte;
    if (uos_getpid() != 1 || uos_nfd_read(3, &byte, 1) != UOS_EBADF) { return 11; }
    int64_t written = uos_replace("/inside.txt", "sandbox", 7);
    if (allowed ? written != 7 : written != UOS_EACCES) { return 5; }
    if (uos_open("/data/home/bob/private.txt", UOS_READ) >= 0 ||
        uos_open("/../data/home/bob/private.txt", UOS_READ) >= 0) {
        return 6;
    }
    const struct uos_tcp_peer allowed_peer = {{10, 0, 2, 2}, 4041, 0}, other_peer = {{10, 0, 2, 2}, 4042, 0};
    if (uos_tcp_open(&other_peer) != UOS_EACCES || uos_nfd_tcp_open(&other_peer) != UOS_EACCES) { return 7; }
    int64_t socket = uos_tcp_open(&allowed_peer);
    if (allowed ? socket <= 0 : socket != UOS_EACCES) { return 8; }
    if (socket > 0) { (void)uos_tcp_close((uint64_t)socket); }
    if (uos_fork() != UOS_EACCES) { return 9; }
    uos_puts("PASS: signed sandbox resource policy.\n");
    return 0;
}
