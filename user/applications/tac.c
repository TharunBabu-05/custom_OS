/* tac [FILE...] (task 625): prints lines last first. The whole input, at
 * most 4 MiB, is held in an anonymous mapping. */
#include "file_input.h"
#include "libc.h"
#include "text_io.h"

enum { TAC_BYTES = 4 << 20 };

int app_main(void)
{
    int64_t argc = uos_argc();
    int64_t base = uos_mmap(0, TAC_BYTES, UOS_READ | UOS_WRITE, UOS_MAP_ANON | UOS_MAP_PRIVATE, 0, 0);
    if (base < 0) {
        uos_puts("tac: out of memory\n");
        return 1;
    }
    char *data = (char *)(uintptr_t)base;
    size_t used = 0;
    for (unsigned arg = argc > 1 ? 1 : 0; arg < (argc > 1 ? (unsigned)argc : 1u); ++arg) {
        int64_t input = text_open_input(arg);
        if (input < 0) {
            uos_puts("tac: cannot open input\n");
            return 1;
        }
        for (;;) {
            if (used == TAC_BYTES) {
                uos_puts("tac: input larger than 4 MiB\n");
                return file_input_finish(input, 1);
            }
            size_t room = TAC_BYTES - used > TEXT_IO_BYTES ? TEXT_IO_BYTES : TAC_BYTES - used;
            /* One read moves at most TEXT_IO_BYTES. The kernel copies only
             * into pages already mapped writable, and an anonymous page is
             * mapped on its first touch. */
            data[used] = 0;
            data[used + room - 1] = 0;
            int64_t n = file_input_read(input, data + used, room);
            if (n < 0) {
                uos_puts("tac: read failed\n");
                return file_input_finish(input, 1);
            }
            if (!n) { break; }
            used += (size_t)n;
        }
        /* Each file's last line ends with a newline before the next file. */
        if (used && data[used - 1] != '\n') {
            if (used == TAC_BYTES) { return file_input_finish(input, 1); }
            data[used++] = '\n';
        }
        if (file_input_finish(input, 0)) { return 1; }
    }
    size_t end = used;
    while (end) {
        size_t start = end - 1;
        while (start && data[start - 1] != '\n') { --start; }
        if (!text_write(data + start, end - start)) { return 1; }
        end = start;
    }
    return 0;
}
