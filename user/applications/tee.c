/* tee [-a] [FILE...] (task 624): copies standard input to standard output
 * and to each file, truncating them unless -a appends. */
#include "file_input.h"
#include "libc.h"
#include "text_io.h"

int app_main(void)
{
    int64_t argc = uos_argc();
    int64_t files[APP_ARG_LIMIT];
    unsigned count = 0, at = 1, flags = UOS_WRITE | UOS_CREATE | UOS_TRUNC;
    char path[256];
    if (at < argc && uos_arg(at, path, sizeof(path)) == 2 && path[0] == '-' && path[1] == 'a') {
        flags = UOS_WRITE | UOS_CREATE | UOS_APPEND;
        ++at;
    }
    int status = 0;
    for (; at < argc; ++at) {
        if (uos_arg(at, path, sizeof(path)) <= 0) { return 2; }
        int64_t handle = uos_open(path, flags);
        if (handle < 0) {
            printf("tee: %s: cannot open\n", path);
            status = 1;
            continue;
        }
        files[count++] = handle;
    }
    unsigned char chunk[TEXT_IO_BYTES];
    for (;;) {
        int64_t n = file_input_read(0, chunk, sizeof(chunk));
        if (n < 0) {
            status = 1;
            break;
        }
        if (!n) { break; }
        if (!text_write(chunk, (size_t)n)) { status = 1; }
        for (unsigned i = 0; i < count; ++i) {
            for (int64_t done = 0; files[i] >= 0 && done < n;) {
                int64_t w = uos_write_file((uint64_t)files[i], chunk + done, (size_t)(n - done));
                if (w <= 0) {
                    status = 1;
                    break;
                }
                done += w;
            }
        }
    }
    for (unsigned i = 0; i < count; ++i) {
        if (uos_close((uint64_t)files[i])) { status = 1; }
    }
    return status;
}
