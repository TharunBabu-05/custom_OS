#include "user.h"

enum { PAYLOAD_BYTES = 48 * 1024 };

static unsigned char pattern(size_t index) { return (unsigned char)(index * 31u ^ (index >> 7)); }

static int produce(bool early)
{
    unsigned char bytes[512];
    for (size_t at = 0; at < PAYLOAD_BYTES; at += sizeof(bytes)) {
        for (size_t i = 0; i < sizeof(bytes); ++i) { bytes[i] = pattern(at + i); }
        int64_t written = uos_write(bytes, sizeof(bytes));
        if (written < 0) { return early && written == UOS_EPIPE ? 0 : 1; }
        if (written != sizeof(bytes)) { return 2; }
    }
    return early ? 3 : 0;
}

static int consume(void)
{
    unsigned char bytes[193];
    size_t at = 0;
    for (;;) {
        int64_t count = uos_stdin(bytes, sizeof(bytes));
        if (count <= 0) { return count || at != PAYLOAD_BYTES ? 4 : 0; }
        if ((uint64_t)count > PAYLOAD_BYTES - at) { return 5; }
        for (int64_t i = 0; i < count; ++i) {
            if (bytes[i] != pattern(at++)) { return 6; }
        }
    }
}

static int64_t run(const char *left, const char *right, unsigned seconds)
{
    struct app_args args[2];
    return app_args_parse(left, &args[0]) && app_args_parse(right, &args[1])
        ? uos_pipe_chain(args, 2, seconds, 0, UOS_PIPE_INHERIT_STREAMS)
        : UOS_ERROR;
}

int app_main(void)
{
    if (uos_argc() > 1) {
        char mode[2];
        if (uos_arg(1, mode, sizeof(mode)) != 1) { return 7; }
        if (mode[0] == 'c') { return consume(); }
        if (mode[0] == 'q') { return 0; }
        return produce(mode[0] == 'e');
    }
    for (unsigned i = 0; i < 3; ++i) {
        if (run("/boot/RVSMP.ELF p", "/boot/RVSMP.ELF c", 5)) { return 8; }
    }
    const int early_status = 74; /* Broken pipe on legacy stdout marks the stage's I/O as failed. */
    if (run("/boot/RVSMP.ELF e", "/boot/RVSMP.ELF q", 5) != early_status ||
        run("/boot/SPIN.ELF", "/boot/SPIN.ELF", 1) != 124) {
        return 9;
    }
    uos_puts("PASS: RV64 pipeline byte parity, backpressure, early close and timeout.\n");
    return 0;
}
