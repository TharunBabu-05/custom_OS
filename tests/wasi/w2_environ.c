#include "wasi.h"
void _start(void)
{
    u32 count = 0, bytes = 0;
    static char *env[16];
    static char buffer[512];
    if (environ_sizes_get(&count, &bytes) || count > 16 || bytes > sizeof(buffer) || environ_get(env, buffer)) {
        proc_exit(1);
    }
    for (u32 i = 0; i < count; ++i) {
        if (same(env[i], "GREETING=", 9)) {
            put("greeting=");
            put(env[i] + 9);
            put(" vars=");
            putn(count);
            put("\n");
            proc_exit(0);
        }
    }
    put("no greeting\n");
    proc_exit(1);
}
