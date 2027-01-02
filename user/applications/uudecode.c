/* uudecode [-p | -o OUTFILE] [FILE] (task 697): decodes every uuencoded
 * file, traditional or base64, in FILE or standard input. Each is written
 * to the name in its begin line, to OUTFILE (one file only), or with -p
 * to standard output. */
#include "file_input.h"
#include "libc.h"
#include "text_io.h"
#include "uucode.h"

struct output {
    bool to_stdout, failed;
    const char *forced;
    int64_t handle;
    unsigned files;
};

static bool finish_file(struct output *out)
{
    bool ok = out->handle <= 0 || uos_close((uint64_t)out->handle) == 0;
    out->handle = 0;
    return ok;
}
static bool begin_file(void *context, const char *name, unsigned mode)
{
    struct output *out = context;
    (void)mode; /* OurOS files have no permission bits */
    if (!finish_file(out)) { return false; }
    if (out->to_stdout) { return true; }
    if (out->forced && out->files++) {
        uos_puts("uudecode: -o takes one file, and the input has more\n");
        return false;
    }
    const char *path = out->forced ? out->forced : name;
    out->handle = uos_open(path, UOS_WRITE | UOS_CREATE | UOS_TRUNC);
    if (out->handle < 0) {
        printf("uudecode: %s: cannot create\n", path);
        out->handle = 0;
        return false;
    }
    return true;
}
static bool write_data(void *context, const char *data, size_t bytes)
{
    struct output *out = context;
    if (out->to_stdout) { return text_write(data, bytes); }
    for (size_t done = 0; done < bytes;) {
        int64_t n = uos_write_file((uint64_t)out->handle, data + done, bytes - done);
        if (n <= 0) { return false; }
        done += (size_t)n;
    }
    return true;
}

int app_main(void)
{
    int64_t argc = uos_argc();
    unsigned at = 1;
    static char arg[256], forced[256];
    struct output out = {false, false, NULL, 0, 0};
    for (; at < argc; ++at) {
        if (uos_arg(at, arg, sizeof(arg)) < 2 || arg[0] != '-') { break; }
        if (!strcmp(arg, "-p")) {
            out.to_stdout = true;
        } else if (!strcmp(arg, "-o") && at + 1 < argc && uos_arg(++at, forced, sizeof(forced)) > 0) {
            out.forced = forced;
        } else {
            at = (unsigned)argc + 1;
        }
    }
    if (at + 1 < argc || at > argc || (out.to_stdout && out.forced)) {
        uos_puts("Usage: uudecode [-p | -o OUTFILE] [FILE]\n");
        return 2;
    }
    int64_t input = text_open_input(at < argc ? at : 0);
    if (input < 0) {
        uos_puts("uudecode: cannot open input\n");
        return 1;
    }
    static struct uu_decoder decoder;
    uu_decode_init(&decoder);
    char chunk[TEXT_IO_BYTES];
    int64_t n = 0;
    bool ok = true;
    while (ok && (n = file_input_read(input, chunk, sizeof(chunk))) > 0) {
        ok = uu_decode_feed(&decoder, chunk, (size_t)n, begin_file, write_data, &out);
    }
    ok = ok && n == 0 && uu_decode_end(&decoder, begin_file, write_data, &out);
    ok = finish_file(&out) && ok;
    if (!ok && decoder.error) { printf("uudecode: line %lu: %s\n", decoder.line_number, decoder.error); }
    return file_input_finish(input, ok ? 0 : 1);
}
