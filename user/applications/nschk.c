#include "user.h"
#include "libc.h"

static bool text_file(const char *path, const char *expected)
{
    int64_t fd = uos_open(path, UOS_READ);
    if (fd < 0) { return false; }
    char text[192];
    int64_t n = uos_read((uint64_t)fd, text, sizeof(text) - 1);
    bool closed = !uos_close((uint64_t)fd);
    if (n < 0 || !closed) { return false; }
    text[n] = 0;
    return expected[0] == '\n' ? strstr(text, expected) != NULL : !strcmp(text, expected);
}

static bool cwd_is(const char *expected)
{
    char cwd[128];
    return uos_getcwd(cwd, sizeof(cwd)) >= 0 && !strcmp(cwd, expected);
}
static int64_t symlink(const char *target, const char *path)
{
    return uos_call(
        UOS_SYS_VFS_CONTROL, UOS_VFS_SYMLINK, (uintptr_t)target, uos_length(target), (uintptr_t)path, uos_length(path),
        0);
}

static int inside(uint64_t outside_pid, uint64_t outside_fd)
{
    struct uos_entry entry;
    struct uos_net_stats net;
    struct uos_process_page page;
    char byte;
    if (uos_getpid() != 1 || uos_gettid() != 1 || uos_read(outside_fd, &byte, 1) >= 0 || uos_processes_page(&page, 0) ||
        page.caller_pid != 1 || page.count != 1 || page.entries[0].process.parent_pid ||
        !text_file("/proc/1/status", "\nPid:\t1\nPPid:\t0\n") || uos_stat("/proc/net/tcp", &entry) >= 0 ||
        uos_net_stats(&net) != UOS_EACCES || uos_child_cancel(outside_pid) != UOS_ECHILD) {
        return 10;
    }
    if (!cwd_is("/") || uos_stat("/tmp/outside", &entry) >= 0 || uos_stat("/../../tmp/outside", &entry) >= 0 ||
        uos_stat("/outside-link", &entry) >= 0 || !text_file("/absolute", "root-data") || uos_chdir("/proc/1/../..") ||
        !cwd_is("/") || uos_readdir("/", 0, &entry) != 1 || strcmp(entry.name, "proc")) {
        return 11;
    }
    int64_t unix_fd = uos_socket(UOS_AF_UNIX, UOS_SOCK_DGRAM, 0);
    if (unix_fd < 0 || uos_connect((unsigned)unix_fd, "/ns-check") != UOS_ENOENT ||
        uos_bind((unsigned)unix_fd, "/ns-check")) {
        return 12;
    }
    int64_t port = uos_port_listen("ns-check");
    if (port < 0 || uos_port_close((uint64_t)port)) { return 13; }
    int64_t nested = uos_clone_namespace(UOS_CLONE_NEWPID, NULL);
    if (!nested) { return uos_getpid() == 1 && text_file("/proc/1/status", "\nPid:\t1\nPPid:\t0\n") ? 0 : 14; }
    if (nested != 2 || uos_wait((uint64_t)nested)) { return 15; }
    int64_t child = uos_fork();
    if (!child) {
        int64_t peer = uos_socket(UOS_AF_UNIX, UOS_SOCK_DGRAM, 0);
        return uos_getpid() == 3 && text_file("/proc/3/status", "\nPid:\t3\nPPid:\t1\n") && peer >= 0 &&
                !uos_connect((unsigned)peer, "/ns-check") && uos_nfd_write((unsigned)peer, "x", 1) == 1
            ? 0
            : 16;
    }
    if (child != 3 || uos_wait((uint64_t)child) || uos_nfd_read((unsigned)unix_fd, &byte, 1) != 1 || byte != 'x') {
        return 17;
    }
    child = uos_fork();
    if (!child) {
        struct uos_message msg;
        if (uos_ipc_recv(1, &msg, 2000) || msg.bytes != sizeof(uint64_t)) { return 23; }
        uint64_t token = 0;
        memcpy(&token, msg.data, sizeof(token));
        int64_t mapped = uos_vm_map(token);
        if (mapped <= 0 || *(const volatile unsigned char *)(uintptr_t)mapped != 'V') { return 24; }
        msg = (struct uos_message){.peer = 1, .bytes = 1, .data = {'K'}};
        if (uos_ipc_send(&msg, 2000) || uos_ipc_recv(1, &msg, 2000)) { return 25; }
        return uos_vm_map(token) == UOS_ENOENT ? 0 : 26;
    }
    if (child != 4) { return 27; }
    uint64_t vm_token = 0;
    int64_t shared = uos_vm_create((uint64_t)child, 1, UOS_READ, &vm_token);
    if (shared <= 0) { return 28; }
    ((unsigned char *)(uintptr_t)shared)[0] = 'V';
    struct uos_message vm_msg = {.peer = (uint64_t)child, .bytes = sizeof(vm_token)};
    memcpy(vm_msg.data, &vm_token, sizeof(vm_token));
    if (uos_ipc_send(&vm_msg, 2000) || uos_ipc_recv((uint64_t)child, &vm_msg, 2000) || vm_msg.bytes != 1 ||
        vm_msg.data[0] != 'K' || uos_vm_revoke(vm_token)) {
        return 29;
    }
    vm_msg = (struct uos_message){.peer = (uint64_t)child, .bytes = 1, .data = {'R'}};
    if (uos_ipc_send(&vm_msg, 2000) || uos_vm_unmap(vm_token) || uos_wait((uint64_t)child)) { return 30; }
    if (uos_pivot_root("/sub") || !cwd_is("/") || uos_stat("/value", &entry) >= 0 ||
        !text_file("/inside", "sub-data") || uos_nfd_close((unsigned)unix_fd) != UOS_EBADF ||
        !text_file("/proc/1/status", "\nPid:\t1\nPPid:\t0\n")) {
        return 18;
    }
    child = uos_fork();
    if (!child) {
        if (uos_sleep_ms(160) < 0) { return 19; }
        return uos_replace("/survived", "bad", 3) == 3 ? 0 : 19;
    }
    return child == 5 ? 0 : 19;
}

int app_main(void)
{
    if (uos_argc() == 2) {
        char mode[12];
        if (uos_arg(1, mode, sizeof(mode)) > 0 && !memcmp(mode, "limited", 8)) {
            struct uos_cgroup_info group;
            if (uos_getpid() == 1 && cwd_is("/") && !uos_cgroup_info(&group) && group.depth &&
                uos_key_find("container-test") == UOS_EACCES) {
                uos_puts("PASS: container quotas and inherited syscall filter.\n");
                return 0;
            }
            return 22;
        }
        return uos_getpid() == 1 && cwd_is("/") && text_file("/proc/1/status", "\nPid:\t1\nPPid:\t0\n") ? 0 : 20;
    }
    if (uos_mkdir("/tmp/ns-check") || uos_mkdir("/tmp/ns-check/sub") ||
        uos_replace("/tmp/ns-check/value", "root-data", 9) != 9 ||
        uos_replace("/tmp/ns-check/sub/inside", "sub-data", 8) != 8 || symlink("/value", "/tmp/ns-check/absolute") ||
        symlink("/tmp/outside", "/tmp/ns-check/outside-link") || uos_replace("/tmp/outside", "host-data", 9) != 9) {
        return 1;
    }
    int64_t outside_fd = uos_open("/tmp/outside", UOS_READ);
    int64_t host_socket = uos_socket(UOS_AF_UNIX, UOS_SOCK_DGRAM, 0);
    int64_t host_port = uos_port_listen("ns-check");
    if (outside_fd < 0 || host_socket < 0 || host_port < 0 || uos_bind((unsigned)host_socket, "/ns-check")) {
        return 2;
    }
    uint64_t outside_pid = (uint64_t)uos_getpid();
    unsigned flags = UOS_CLONE_NEWPID | UOS_CLONE_NEWNS | UOS_CLONE_NEWNET;
    int64_t child = uos_clone_namespace(flags, "/tmp/ns-check");
    if (!child) { return inside(outside_pid, (uint64_t)outside_fd); }
    if (child < 2) { return 3; }
    int64_t status = uos_wait((uint64_t)child);
    if (status) { return status > 0 && status < 256 ? (int)status : 4; }
    struct uos_entry entry;
    if (uos_sleep_ms(210) < 0 || uos_stat("/tmp/ns-check/sub/survived", &entry) >= 0 ||
        !text_file("/tmp/outside", "host-data")) {
        return 5;
    }

    child = uos_clone_namespace(flags, "/boot");
    if (!child) {
        struct app_args args;
        if (!app_args_parse("/NSCHK.ELF exec", &args)) { return 21; }
        (void)uos_exec(&args);
        return 21;
    }
    if (child < 2 || uos_wait((uint64_t)child)) { return 6; }
    if (uos_close((uint64_t)outside_fd) || uos_nfd_close((unsigned)host_socket) ||
        uos_port_close((uint64_t)host_port) || uos_remove("/tmp/outside", false) ||
        uos_remove("/tmp/ns-check/absolute", false) || uos_remove("/tmp/ns-check/outside-link", false) ||
        uos_remove("/tmp/ns-check/value", false) || uos_remove("/tmp/ns-check/sub/inside", false) ||
        uos_remove("/tmp/ns-check/sub", true) || uos_remove("/tmp/ns-check", true)) {
        return 7;
    }
    uos_puts("PASS: namespace PIDs, rooted paths, private sockets, pivot, exec and cleanup.\n");
    return 0;
}
