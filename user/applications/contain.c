#include "text_io.h"
#include "libc.h"
#include "pledge.h"

/* Task 611: contain run [--pages N] [--cpu US] IMAGE NAME [ARGS...] starts
 * a container from an image built by cimage. Its root is a snapshot of the
 * image's merged root at /data/containers/NAME, so containers from one
 * image share blocks but not changes; it gets new PID, mount and network
 * namespaces, its own resource group (the image's LIMIT unless overridden),
 * CONTAINER=NAME, and the image's UNVEIL and PLEDGE, before its ENTRY runs
 * with ARGS appended. */
static int run_image(int64_t argc)
{
    static char manifest[4096];
    char word[160], image[64] = "", name[40] = "", path[192], dir[96], entry[192] = "", promises[64] = "";
    char unveils[4][96];
    unsigned pages = 0, cpu = 0, image_pages = 256, image_cpu = 100000, count = 0, at = 2;
    for (; at + 1 < (unsigned)argc && uos_arg(at, word, sizeof(word)) > 0 && word[0] == '-'; at += 2) {
        unsigned *target = !strcmp(word, "--pages") ? &pages : !strcmp(word, "--cpu") ? &cpu : NULL;
        if (!target || uos_arg(at + 1, word, sizeof(word)) <= 0 || sscanf(word, "%u", target) != 1 || !*target) {
            uos_puts("contain: --pages and --cpu take a positive number\n");
            return 2;
        }
    }
    if (at + 2 > (unsigned)argc || uos_arg(at, image, sizeof(image)) <= 0 || uos_arg(at + 1, name, sizeof(name)) <= 0) {
        uos_puts("Usage: contain run [--pages N] [--cpu US] IMAGE NAME [ARGS...]\n");
        return 2;
    }
    for (const char *c = name; *c; ++c) {
        if (!((*c >= 'a' && *c <= 'z') || (*c >= '0' && *c <= '9') || *c == '-')) {
            uos_puts("contain: container names use a-z, 0-9 and '-'\n");
            return 2;
        }
    }
    snprintf(path, sizeof(path), "/data/images/%s.img", image);
    int64_t h = uos_open(path, UOS_READ), used = 0;
    for (int64_t n = 1; h >= 0 && n > 0 && used < (int64_t)sizeof(manifest) - 1; used += n) {
        size_t want = sizeof(manifest) - 1 - (size_t)used;
        n = uos_read((uint64_t)h, manifest + used, want > 512 ? 512 : want);
        if (n <= 0) { break; }
    }
    if (h >= 0) { (void)uos_close((uint64_t)h); }
    manifest[used > 0 ? used : 0] = 0;
    if (strncmp(manifest, "OURIMG1\n", 8)) {
        printf("contain: no image %s\n", image);
        return 1;
    }
    for (char *line = manifest, *next; line && *line; line = next) {
        next = strchr(line, '\n');
        if (next) { *next++ = 0; }
        if (!strncmp(line, "entry ", 6)) {
            snprintf(entry, sizeof(entry), "%s", line + 6);
        } else if (!strncmp(line, "limit ", 6)) {
            sscanf(line + 6, "%u %u", &image_pages, &image_cpu);
        } else if (!strncmp(line, "pledge ", 7) && strcmp(line + 7, "-")) {
            snprintf(promises, sizeof(promises), "%s", line + 7);
        } else if (!strncmp(line, "unveil ", 7) && count < 4) {
            snprintf(unveils[count++], sizeof(unveils[0]), "%s", line + 7);
        }
    }
    struct app_args args;
    if (!entry[0] || !app_args_parse(entry, &args)) {
        uos_puts("contain: the image has no valid entry\n");
        return 1;
    }
    for (unsigned i = at + 2; i < (unsigned)argc && args.count < APP_ARG_LIMIT; ++i) {
        int64_t n = uos_arg(i, args.bytes + args.used, sizeof(args.bytes) - args.used);
        if (n < 0 || args.used + (unsigned)n + 1 > sizeof(args.bytes)) { return 2; }
        args.offset[args.count++] = args.used;
        args.used += (unsigned)n + 1;
    }
    (void)uos_mkdir("/data/containers");
    snprintf(dir, sizeof(dir), "/data/containers/%s", name);
    snprintf(path, sizeof(path), "/data/images/%s.root", image);
    struct uos_entry e;
    if (!uos_stat(dir, &e)) {
        printf("contain: container %s exists\n", name);
        return 1;
    }
    if (uos_snapshot(path, dir)) {
        printf("contain: cannot snapshot %s\n", path);
        return 1;
    }
    struct uos_cgroup_limits limits = {pages ? pages : image_pages, cpu ? cpu : image_cpu, 100000, 0};
    int64_t child = uos_clone_namespace(UOS_CLONE_NEWPID | UOS_CLONE_NEWNS | UOS_CLONE_NEWNET, dir);
    if (child < 0) {
        uos_puts("contain: namespace creation failed\n");
        return 1;
    }
    if (!child) {
        if (uos_cgroup_create(&limits) || uos_setenv("CONTAINER", name)) {
            uos_puts("contain: resource group refused\n");
            return 125;
        }
        for (unsigned i = 0; i < count; ++i) {
            char where[80], rights_text[8];
            unsigned rights = 0;
            if (sscanf(unveils[i], "%79s %7s", where, rights_text) != 2) { return 125; }
            for (const char *r = rights_text; *r; ++r) {
                rights |= *r == 'r' ? UOS_UNVEIL_READ
                    : *r == 'w'     ? UOS_UNVEIL_WRITE
                    : *r == 'c'     ? UOS_UNVEIL_CREATE
                    : *r == 'x'     ? UOS_UNVEIL_EXEC
                                    : 0;
            }
            if (uos_unveil(where, rights)) { return 125; }
        }
        if ((count && uos_unveil_lock()) || (promises[0] && uos_pledge(promises, true))) {
            uos_puts("contain: sandbox refused\n");
            return 125;
        }
        (void)uos_exec(&args);
        uos_puts("contain: could not start the image entry\n");
        return 126;
    }
    int64_t code = uos_wait((uint64_t)child);
    printf("container %s exit=%lld\n", name, (long long)code);
    return code >= 0 && code <= 255 ? (int)code : 1;
}

int app_main(void)
{
    char root[256], option[20];
    int64_t argc = uos_argc();
    if (argc >= 2 && uos_arg(1, option, sizeof(option)) > 0 && text_equal(option, "run")) { return run_image(argc); }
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
        uos_puts(
            "Usage: contain [--limit PAGES CPU_US] ROOT /PROGRAM.ELF [ARGS...]\n"
            "       contain run [--pages N] [--cpu US] IMAGE NAME [ARGS...]\n");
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
