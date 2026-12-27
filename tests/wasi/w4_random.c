#include "wasi.h"
void _start(void)
{
    static u8 a[100], b[100];
    if (random_get(a, sizeof(a)) || random_get(b, sizeof(b))) { proc_exit(1); }
    u32 differ = 0, zero = 0;
    for (u32 i = 0; i < sizeof(a); ++i) {
        differ += a[i] != b[i];
        zero += !a[i];
    }
    put(differ > 50 && zero < 20 ? "random ok\n" : "random weak\n");
    proc_exit(differ > 50 ? 0 : 1);
}
