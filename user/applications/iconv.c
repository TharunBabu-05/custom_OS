/* iconv -f FROM -t TO [-c] [FILE] (task 665): converts between UTF-8,
 * UTF-16LE/BE, UTF-32LE/BE, ISO-8859-1 and ASCII. -c drops invalid input
 * and characters the target cannot hold. */
#include "charconv.h"
#include "libc.h"
#include "text_io.h"

static bool write_out(void *context, const void *data, size_t bytes)
{
    (void)context;
    return text_write(data, bytes);
}

int app_main(void)
{
    int64_t argc = uos_argc();
    enum cc_encoding from = CC_NONE, to = CC_NONE;
    bool skip = false;
    unsigned at = 1;
    char arg[32];
    for (; at < argc; ++at) {
        if (uos_arg(at, arg, sizeof(arg)) < 2 || arg[0] != '-') { break; }
        if (!strcmp(arg, "-c")) {
            skip = true;
            continue;
        }
        bool f = !strcmp(arg, "-f"), t = !strcmp(arg, "-t");
        if ((!f && !t) || at + 1 >= argc || uos_arg(++at, arg, sizeof(arg)) <= 0) { goto usage; }
        enum cc_encoding e = cc_find(arg);
        if (e == CC_NONE) {
            printf("iconv: unknown encoding %s\n", arg);
            return 2;
        }
        if (f) {
            from = e;
        } else {
            to = e;
        }
    }
    if (from == CC_NONE || to == CC_NONE || argc - at > 1) { goto usage; }
    int64_t input = text_open_input(at < argc ? at : 0);
    if (input < 0) {
        uos_puts("iconv: cannot open input\n");
        return 1;
    }
    struct cc_state s;
    cc_init(&s, from, to, skip);
    unsigned char chunk[TEXT_IO_BYTES];
    int status = CC_OK;
    int64_t n;
    while (!status && (n = file_input_read(input, chunk, sizeof(chunk))) > 0) {
        status = cc_convert(&s, chunk, (size_t)n, write_out, NULL);
    }
    if (!status) { status = cc_finish(&s); }
    if (status == CC_INVALID) { printf("iconv: invalid input at byte %llu\n", (unsigned long long)s.offset); }
    if (status == CC_UNENCODABLE) { printf("iconv: cannot convert at byte %llu\n", (unsigned long long)s.offset); }
    return file_input_finish(input, status ? 1 : 0);
usage:
    uos_puts("Usage: iconv -f FROM -t TO [-c] [FILE]\n");
    return 2;
}
