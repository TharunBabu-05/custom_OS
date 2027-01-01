/* file FILE... (task 664): names each file's type from its first bytes. */
#include "filetype.h"
#include "libc.h"
#include "text_io.h"

int app_main(void)
{
    int64_t argc = uos_argc();
    if (argc < 2) {
        uos_puts("Usage: file FILE...\n");
        return 2;
    }
    int result = 0;
    static unsigned char probe[FT_PROBE_BYTES];
    for (unsigned arg = 1; arg < argc; ++arg) {
        char name[256], kind[160];
        if (uos_arg(arg, name, sizeof(name)) <= 0) { return 2; }
        int64_t input = text_open_input(arg);
        if (input < 0) {
            printf("%s: cannot open\n", name);
            result = 1;
            continue;
        }
        size_t used = 0;
        while (used < sizeof(probe)) {
            int64_t n = file_input_read(input, probe + used, TEXT_IO_BYTES);
            if (n <= 0) { break; }
            used += (size_t)n;
        }
        (void)file_input_finish(input, 0);
        ft_identify(probe, used, kind, sizeof(kind));
        printf("%s: %s\n", name, kind);
    }
    return result;
}
