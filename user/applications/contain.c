#include "text_io.h"

int app_main(void)
{
    char root[256], option[20];
    int64_t argc = uos_argc();
    bool limited = argc >= 2 && uos_arg(1, option, sizeof(option)) > 0 && text_equal(option, "--limit");
    unsigned root_arg = limited ? 4 : 1, program = root_arg + 1;
    struct uos_cgroup_limits limits = {.period_us = 100000};
    if (limited) {
        unsigned pages, cpu;
        if (argc <= program || uos_arg(2, option, sizeof(option)) <= 0 || !text_count(option, UINT32_MAX, &pages) ||
            !pages || uos_arg(3, option, sizeof(option)) <= 0 || !text_count(option, limits.period_us, &cpu) || !cpu) {
            uos_puts("contain: expected a positive page cap and CPU microseconds per 100 ms\n");
            return 2;
        }
        limits.pages = pages;
        limits.quota_us = cpu;
    }
    if (argc <= program || argc - program > APP_ARG_LIMIT || uos_arg(root_arg, root, sizeof(root)) <= 0) {
        uos_puts("Usage: contain [--limit PAGES CPU_US] ROOT /PROGRAM.ELF [ARGS...]\n");
        return 2;
    }
    struct app_args args = {0};
    for (unsigned i = program; i < (unsigned)argc; ++i) {
        size_t room = sizeof(args.bytes) - args.used;
        int64_t n = uos_arg(i, args.bytes + args.used, room);
        if (n < 0 || (size_t)n >= room || (i == program && args.bytes[0] != '/')) { return 2; }
        args.offset[args.count++] = args.used;
        args.used += (unsigned)n + 1;
    }
    int64_t child = uos_clone_namespace(UOS_CLONE_NEWPID | UOS_CLONE_NEWNS | UOS_CLONE_NEWNET, root);
    if (child < 0) {
        uos_puts("contain: namespace creation failed\n");
        return 1;
    }
    if (!child) {
        if (limited) {
            struct uos_syscall_filter filter = {0};
            filter.rule[UOS_SYS_PTRACE] = (uint8_t)-UOS_EACCES;
            filter.rule[UOS_SYS_FIREWALL] = (uint8_t)-UOS_EACCES;
            filter.rule[UOS_SYS_KEYCTL] = (uint8_t)-UOS_EACCES;
            if (uos_cgroup_create(&limits) ||
                uos_call4(UOS_SYS_POLICY_RESTRICT, UOS_POLICY_FILTER, (uintptr_t)&filter, sizeof(filter), 0)) {
                uos_puts("contain: resource or syscall policy refused\n");
                return 125;
            }
        }
        (void)uos_exec(&args);
        uos_puts("contain: could not start program inside root\n");
        return 126;
    }
    int64_t code = uos_wait((uint64_t)child);
    return code >= 0 && code <= 255 ? (int)code : 1;
}
