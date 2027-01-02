/* printf FORMAT [ARGUMENT...] (task 624); see shutil_printf. */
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
    if (argc < 2) {
        uos_puts("Usage: printf FORMAT [ARGUMENT...]\n");
        return 2;
    }
    static char pool[APP_ARG_BYTES + APP_ARG_LIMIT];
    const char *args[APP_ARG_LIMIT];
    size_t used = 0;
    for (unsigned i = 1; i < argc; ++i) {
        size_t room = sizeof(pool) - used > 512 ? 512 : sizeof(pool) - used;
        int64_t n = uos_arg(i, pool + used, room);
        if (n < 0) { return 2; }
        args[i - 1] = pool + used;
        used += (size_t)n + 1;
    }
    return shutil_printf(args[0], args + 1, (unsigned)argc - 2, write_out, NULL, write_out);
}
