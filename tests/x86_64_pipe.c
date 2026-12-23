#include "user.h"
#include "libc.h"

enum { DATA_BYTES = 32768 };

static unsigned char pattern(size_t offset) { return (unsigned char)(offset * 29u + (offset >> 8)); }

static int produce(void)
{
    unsigned char bytes[2301];
    size_t offset = 0;
    while (offset < DATA_BYTES) {
        size_t count = DATA_BYTES - offset;
        if (count > sizeof(bytes)) { count = sizeof(bytes); }
        for (size_t i = 0; i < count; ++i) { bytes[i] = pattern(offset + i); }
        int64_t sent = uos_nfd_write(1, bytes, count);
        if (sent <= 0 || (uint64_t)sent > count) { return 1; }
        offset += (size_t)sent;
    }
    if (uos_nfd_close(1) || uos_nfd_write(1, bytes, 1) != UOS_EBADF) { return 2; }
    return 0;
}

static int consume(void)
{
    unsigned char bytes[379];
    size_t offset = 0;
    if (uos_nfd_read(0, NULL, 1) != UOS_EFAULT) { return 3; }
    for (;;) {
        int64_t got = uos_nfd_read(0, bytes, sizeof(bytes));
        if (got < 0) { return 4; }
        if (!got) { break; }
        for (int64_t i = 0; i < got; ++i) {
            if (offset >= DATA_BYTES || bytes[i] != pattern(offset++)) { return 5; }
        }
    }
    return offset == DATA_BYTES && uos_stdin(bytes, 1) == 0 ? 0 : 6;
}

static int broken_pipe(void)
{
    const unsigned char bytes[1024] = {0};
    int64_t status = uos_nfd_write(1, bytes, sizeof(bytes));
    if (status == (int64_t)sizeof(bytes)) { status = uos_nfd_write(1, bytes, sizeof(bytes)); }
    return status == UOS_EPIPE ? 41 : 1;
}

static int compare_files(void)
{
    int64_t source = uos_open("/boot/HELLO.ELF", UOS_READ);
    int64_t output = uos_open("/data/pipe-copy", UOS_READ);
    if (source < 0 || output < 0) { return 1; }
    unsigned char want[367], got[sizeof(want)];
    for (unsigned pass = 0; pass < 2; ++pass) {
        if (pass) {
            if (uos_close((uint64_t)source)) { return 2; }
            source = uos_open("/boot/HELLO.ELF", UOS_READ);
            if (source < 0) { return 3; }
        }
        for (;;) {
            int64_t count = uos_read((uint64_t)source, want, sizeof(want));
            if (count < 0) { return 4; }
            if (!count) { break; }
            if (uos_read((uint64_t)output, got, (size_t)count) != count) { return 5; }
            for (int64_t i = 0; i < count; ++i) {
                if (want[i] != got[i]) { return 6; }
            }
        }
    }
    return uos_read((uint64_t)output, got, 1) || uos_close((uint64_t)source) || uos_close((uint64_t)output);
}

static int check_destination_conflict(void)
{
    struct app_args writer, reader;
    struct uos_stdio io = {.output = "/data/pipe-race"};
    if (!app_args_parse("/boot/X86PIPE.ELF replace", &writer) || !app_args_parse("/boot/CAT.ELF", &reader)) {
        return 1;
    }
    if (uos_pipeline(&writer, &reader, 5, &io) != UOS_EEXIST) { return 2; }
    if (uos_pipeline_append(&writer, &reader, 5, &io) != UOS_EBUSY) { return 3; }
    int64_t fd = uos_open(io.output, UOS_READ);
    if (fd < 0) { return 4; }
    char bytes[16] = {0};
    if (uos_read((uint64_t)fd, bytes, sizeof(bytes) - 1) != 6 || strcmp(bytes, "second") || uos_close((uint64_t)fd) ||
        uos_remove(io.output, 0)) {
        return 5;
    }
    return 0;
}

int app_main(void)
{
    char mode[16];
    if (uos_argc() > 1) {
        if (uos_arg(1, mode, sizeof(mode)) < 0) { return 1; }
        if (!strcmp(mode, "send")) { return produce(); }
        if (!strcmp(mode, "receive")) { return consume(); }
        if (!strcmp(mode, "broken")) { return broken_pipe(); }
        if (!strcmp(mode, "close")) { return uos_nfd_close(0) != 0; }
        if (!strcmp(mode, "status7")) { return 7; }
        if (!strcmp(mode, "status9")) { return 9; }
        if (!strcmp(mode, "compare")) { return compare_files(); }
        if (!strcmp(mode, "conflict")) { return check_destination_conflict(); }
        if (!strcmp(mode, "replace")) {
            const char *path = "/data/pipe-race";
            int64_t fd = uos_open(path, UOS_READ);
            if (fd >= 0 && uos_close((uint64_t)fd)) { return 1; }
            if (uos_replace(path, fd >= 0 ? "second" : "first!", 6) != 6) { return 1; }
            return uos_puts("pipeline writes\n") != 16;
        }
        return 1;
    }

    struct app_args stages[UOS_PIPE_STAGES];
    if (!app_args_parse("/boot/X86PIPE.ELF send", &stages[0]) ||
        !app_args_parse("/boot/X86PIPE.ELF receive", &stages[UOS_PIPE_STAGES - 1])) {
        return 10;
    }
    for (unsigned i = 1; i < UOS_PIPE_STAGES - 1; ++i) {
        if (!app_args_parse("/boot/CAT.ELF", &stages[i])) { return 11; }
    }
    if (uos_pipe_chain(stages, UOS_PIPE_STAGES, 5, NULL, 0)) { return 12; }
    if (!app_args_parse("/boot/MISSING.ELF", &stages[1]) ||
        uos_pipeline(&stages[0], &stages[1], 5, NULL) != UOS_ENOENT) {
        return 13;
    }
    if (!app_args_parse("/boot/CAT.ELF", &stages[1]) || uos_pipe_chain(stages, UOS_PIPE_STAGES, 5, NULL, 0)) {
        return 14;
    }
    if (!app_args_parse("/boot/X86PIPE.ELF broken", &stages[0]) ||
        !app_args_parse("/boot/X86PIPE.ELF close", &stages[1]) || uos_pipeline(&stages[0], &stages[1], 5, NULL) != 41) {
        return 15;
    }
    if (!app_args_parse("/boot/X86PIPE.ELF status7", &stages[0]) ||
        !app_args_parse("/boot/X86PIPE.ELF status9", &stages[1]) ||
        uos_pipeline(&stages[0], &stages[1], 5, NULL) != 9) {
        return 16;
    }
    if (!app_args_parse("/boot/SPIN.ELF", &stages[0]) || !app_args_parse("/boot/CAT.ELF", &stages[1]) ||
        uos_pipeline(&stages[0], &stages[1], 1, NULL) != 124) {
        return 17;
    }
    uos_puts("PASS: x86_64 pipeline streaming, EOF, status, and cleanup.\n");
    return 0;
}
