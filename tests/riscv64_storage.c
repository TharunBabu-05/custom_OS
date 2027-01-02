#include "user.h"

enum { STREAM_BLOCK = 4096, STREAM_BLOCKS = 256 };
#ifdef OUROS_RV64_SHARED_CORE
enum { STREAM_IO = 512 };
#else
enum { STREAM_IO = STREAM_BLOCK };
#endif
static char stream_data[STREAM_BLOCK];

static int stream_check(const char *mode)
{
    if (mode[0] == 't') {
        struct app_args stages[2];
        const struct uos_stdio io = {.output = "/data/stream"};
        if (!app_args_parse("/boot/RVV7.ELF hold", &stages[0]) || !app_args_parse("/boot/CAT.ELF", &stages[1])) {
            return 10;
        }
#ifdef OUROS_RV64_SHARED_CORE
        if (uos_pipe_chain(stages, 2, 2, &io, UOS_PIPE_APPEND | UOS_PIPE_INHERIT_STREAMS) != 124) { return 11; }
#else
        if (uos_pipeline_append(&stages[0], &stages[1], 2, &io) != 124) { return 11; }
#endif
        uos_puts("PASS: timed-out staged append was discarded.\n");
        return 0;
    }
    if (mode[0] == 'w' || mode[0] == 'f' || mode[0] == 'h') {
        unsigned blocks = mode[0] == 'w' ? STREAM_BLOCKS : 16;
        for (unsigned i = 0; i < blocks; ++i) {
            for (unsigned j = 0; j < sizeof(stream_data); ++j) { stream_data[j] = (char)(i * 17 + j * 3); }
            for (unsigned at = 0; at < sizeof(stream_data); at += STREAM_IO) {
                if (uos_write(stream_data + at, STREAM_IO) != STREAM_IO) { return 4; }
            }
        }
        if (mode[0] == 'h') {
            for (;;) { __asm__ volatile("" ::: "memory"); }
        }
        return mode[0] == 'f' ? 7 : 0;
    }
    int64_t file = uos_open("/data/stream", UOS_READ);
    if (file < 0) { return 5; }
    for (unsigned i = 0; i < STREAM_BLOCKS; ++i) {
        for (unsigned at = 0; at < sizeof(stream_data); at += STREAM_IO) {
            if (uos_read((uint64_t)file, stream_data + at, STREAM_IO) != STREAM_IO) { return 6; }
        }
        for (unsigned j = 0; j < sizeof(stream_data); ++j) {
            if ((unsigned char)stream_data[j] != (unsigned char)(i * 17 + j * 3)) { return 8; }
        }
    }
    if (uos_read((uint64_t)file, stream_data, STREAM_IO) != 0 || uos_close((uint64_t)file)) { return 9; }
    uos_puts("PASS: RV64 staged pipeline retained every byte of the 1 MiB file.\n");
    return 0;
}

static int waitpid_pending(void)
{
    int64_t fd = uos_nfd_open("/data/docs/replay.txt", UOS_READ);
    struct uos_file_lock lock = {.length = 1, .mode = UOS_LOCK_EXCLUSIVE};
    if (fd < 0 || uos_nfd_lock((unsigned)fd, &lock)) { return 12; }
    int64_t child = uos_fork();
    if (!child) {
        lock.timeout_ms = 1000;
        return uos_nfd_lock((unsigned)fd, &lock) == UOS_ETIMEDOUT ? 42 : 13;
    }
    int status = -1;
    if (child < 0 || uos_call4(UOS_SYS_WAITPID, (uint64_t)child, (uintptr_t)&status, UOS_WNOHANG, 0) || status != -1 ||
        uos_call4(UOS_SYS_WAITPID, (uint64_t)child, (uintptr_t)&status, 0, 0) != child || status != 42 << 8 ||
        uos_nfd_close((unsigned)fd)) {
        return 14;
    }
    uos_puts("PASS: RV64 waitpid leaves a pending child alone with WNOHANG and reaps it after a blocking wait.\n");
    return 0;
}

int app_main(void)
{
    if (uos_argc() == 2) {
        char mode[8];
        if (uos_arg(1, mode, sizeof(mode)) <= 0) { return 2; }
        return mode[0] == 'p' ? waitpid_pending() : stream_check(mode);
    }
    const char path[] = "/data/docs/descriptor";
    int64_t file = uos_open(path, UOS_READ | UOS_WRITE | UOS_CREATE | UOS_TRUNC);
    if (file < 0) { return 1; }
#ifndef OUROS_RV64_SHARED_CORE
    /* The legacy runtime denies a second open and a rename while the writer holds the path. */
    if (uos_open(path, UOS_READ) != UOS_EBUSY || uos_rename("/data/docs", "/data/elsewhere") != UOS_EBUSY) { return 1; }
#endif
    if (uos_write_file((uint64_t)file, "a", 1) != 1 || uos_seek((uint64_t)file, 3, UOS_SEEK_SET) != 3 ||
        uos_write_file((uint64_t)file, "z", 1) != 1 || uos_close((uint64_t)file)) {
        return 1;
    }
    file = uos_open(path, UOS_WRITE | UOS_APPEND);
    if (file < 0 || uos_write_file((uint64_t)file, "!", 1) != 1 || uos_close((uint64_t)file) || uos_sync()) {
        return 2;
    }
    char bytes[5];
    file = uos_open(path, UOS_READ);
    if (file < 0 || uos_read((uint64_t)file, bytes, sizeof(bytes)) != sizeof(bytes) || bytes[0] != 'a' || bytes[1] ||
        bytes[2] || bytes[3] != 'z' || bytes[4] != '!' || uos_close((uint64_t)file)) {
        return 3;
    }
    uos_puts("PASS: RV64 v7 descriptor writes, sparse growth, append and sync.\n");
    return 0;
}
