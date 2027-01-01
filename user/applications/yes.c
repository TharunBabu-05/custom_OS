/* yes [STRING] (task 624): prints STRING (default y) until output fails. */
#include "libc.h"
#include "text_io.h"

int app_main(void)
{
    char word[256] = "y";
    if (uos_argc() > 2 || (uos_argc() == 2 && uos_arg(1, word, sizeof(word)) < 0)) {
        uos_puts("Usage: yes [STRING]\n");
        return 2;
    }
    static char block[TEXT_IO_BYTES];
    size_t n = strlen(word), used = 0;
    while (used + n + 1 <= sizeof(block)) {
        memcpy(block + used, word, n);
        block[used + n] = '\n';
        used += n + 1;
    }
    if (!used) {
        memcpy(block, word, n);
        block[n] = '\n';
        used = n + 1 > sizeof(block) ? sizeof(block) : n + 1;
    }
    while (text_write(block, used)) {}
    return 0;
}
