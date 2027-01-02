/* seq [-w] [-s SEPARATOR] [FIRST [INCREMENT]] LAST (task 624). */
#include "libc.h"
#include "shutil.h"
#include "text_io.h"

static bool write_out(void *context, const char *data, size_t bytes)
{
    (void)context;
    return text_write(data, bytes);
}

int app_main(void)
{
    int64_t argc = uos_argc();
    static char pool[APP_ARG_BYTES + APP_ARG_LIMIT];
    const char *operands[3], *separator = "\n";
    unsigned count = 0;
    bool pad = false;
    size_t used = 0;
    for (unsigned i = 1; i < argc; ++i) {
        char *arg = pool + used;
        int64_t n = uos_arg(i, arg, sizeof(pool) - used > 512 ? 512 : sizeof(pool) - used);
        if (n < 0) { return 2; }
        used += (size_t)n + 1;
        if (!count && arg[0] == '-' && arg[1] == 'w' && !arg[2]) {
            pad = true;
        } else if (!count && arg[0] == '-' && arg[1] == 's' && !arg[2] && i + 1 < argc) {
            separator = pool + used;
            n = uos_arg(++i, pool + used, sizeof(pool) - used > 512 ? 512 : sizeof(pool) - used);
            if (n < 0) { return 2; }
            used += (size_t)n + 1;
        } else if (count < 3) {
            operands[count++] = arg;
        } else {
            count = 4;
        }
    }
    if (!count || count > 3) {
        uos_puts("Usage: seq [-w] [-s SEPARATOR] [FIRST [INCREMENT]] LAST\n");
        return 2;
    }
    const char *first = count > 1 ? operands[0] : "1", *increment = count == 3 ? operands[1] : NULL;
    int status = shutil_seq(first, increment, operands[count - 1], separator, pad, write_out, NULL);
    if (status == 1) { uos_puts("seq: invalid operand or zero increment\n"); }
    return status;
}
