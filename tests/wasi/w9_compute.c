#include "wasi.h"
static u8 composite[100000];
static u32 fib(u32 n) { return n < 2 ? n : fib(n - 1) + fib(n - 2); }
void _start(void)
{
    u64 sum = 0;
    for (u32 i = 2; i < sizeof(composite); ++i) {
        if (composite[i]) { continue; }
        sum += i;
        for (u32 j = i * 2; j < sizeof(composite); j += i) { composite[j] = 1; }
    }
    put("primes_sum=");
    putn(sum);
    put(" fib25=");
    putn(fib(25));
    put("\n");
    proc_exit(sum == 454396537ULL ? 0 : 1);
}
