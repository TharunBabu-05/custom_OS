#include "wasi.h"
void _start(void)
{
    u64 resolution = 0, before = now(1);
    /* One relative clock subscription: sleep 30 ms. */
    static u8 in[48], out[32];
    u32 events = 0;
    in[0] = 7;
    u64 timeout = 30000000;
    for (int i = 0; i < 8; ++i) { in[24 + i] = (u8)(timeout >> (8 * i)); }
    int r = poll_oneoff(in, out, 1, &events);
    u64 after = now(1), real = now(0);
    if (r || events != 1 || out[0] != 7 || !before || after - before < 30000000 || clock_res_get(1, &resolution) ||
        !resolution) {
        put("clock failed\n");
        proc_exit(1);
    }
    put("slept_ms=");
    putn((after - before) / 1000000 >= 30 ? 30 : 0);
    /* Realtime is UTC: 2026 or later once the guest's clock is set. */
    put(real / 1000000000ULL >= 1767225600ULL ? " realtime=utc\n" : " realtime=unset\n");
    proc_exit(0);
}
