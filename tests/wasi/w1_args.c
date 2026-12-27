#include "wasi.h"
void _start(void)
{
    u32 argc = 0, bytes = 0;
    static char *argv[16];
    static char buffer[512];
    if (args_sizes_get(&argc, &bytes) || argc > 16 || bytes > sizeof(buffer) || args_get(argv, buffer)) {
        proc_exit(1);
    }
    put("argc=");
    putn(argc);
    for (u32 i = 1; i < argc; ++i) {
        put(i == 1 ? " args=" : ",");
        put(argv[i]);
    }
    put("\n");
    proc_exit(0);
}
