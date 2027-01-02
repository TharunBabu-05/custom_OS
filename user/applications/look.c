/* look [-d] [-f] STRING FILE (task 669): lines of the sorted FILE that
 * begin with STRING, found by binary search. */
#include "libc.h"
#include "look.h"
#include "text_io.h"

static int64_t handle;

static long read_at(void *context, uint64_t offset, char *data, size_t bytes)
{
    (void)context;
    if (bytes > TEXT_IO_BYTES) { bytes = TEXT_IO_BYTES; }
    return (long)uos_pread((uint64_t)handle, data, bytes, offset);
}

static bool write_out(void *context, const char *data, size_t bytes)
{
    (void)context;
    return text_write(data, bytes);
}

int app_main(void)
{
    int64_t argc = uos_argc();
    unsigned at = 1;
    bool fold = false, dictionary = false;
    char arg[256], path[256];
    for (; at < argc; ++at) {
        int64_t n = uos_arg(at, arg, sizeof(arg));
        if (n < 2 || arg[0] != '-') { break; }
        for (int64_t i = 1; i < n; ++i) {
            if (arg[i] == 'f') {
                fold = true;
            } else if (arg[i] == 'd') {
                dictionary = true;
            } else {
                goto usage;
            }
        }
    }
    if (argc - at != 2 || uos_arg(at, arg, sizeof(arg)) < 0 || uos_arg(at + 1, path, sizeof(path)) <= 0) { goto usage; }
    handle = uos_open(path, UOS_READ);
    struct uos_file_info info;
    if (handle < 0 || uos_fstat((uint64_t)handle, &info)) {
        printf("look: %s: cannot open\n", path);
        return 2;
    }
    int status = lk_look(read_at, info.bytes, arg, fold, dictionary, write_out, NULL);
    (void)uos_close((uint64_t)handle);
    return status;
usage:
    uos_puts("Usage: look [-d] [-f] STRING FILE\n");
    return 2;
}
