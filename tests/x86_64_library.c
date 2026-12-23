#include "user.h"
#if defined(LEAF)
static int value = 3;
static int *volatile pointer = &value;
int leaf(int increment) { return *pointer += increment; }
#elif defined(WRAP)
extern int leaf(int);
int wrapper(int increment) { return leaf(increment) + 10; }
#else
extern int wrapper(int);
static void address_hex(uintptr_t value)
{
    char text[17];
    static const char digits[] = "0123456789abcdef";
    for (unsigned i = 0; i < 16; ++i) { text[15 - i] = digits[(value >> (i * 4)) & 15]; }
    text[16] = 0;
    uos_puts(text);
}
int app_main(void)
{
    if (wrapper(4) != 17 || wrapper(2) != 19) { return 1; }
    uos_puts("PASS: x86_64 dependent PIE libraries and private relocation state.\n");
    uint32_t eax = 1, ebx, ecx, edx;
    __asm__ volatile("cpuid" : "+a"(eax), "=b"(ebx), "=c"(ecx), "=d"(edx));
    uos_puts("X86_LIBRARY_LAYOUT_V1 entropy=");
    uos_puts(ecx & (1u << 30) ? "rdrand" : "unavailable");
    uos_puts(" app=");
    address_hex((uintptr_t)app_main);
    uos_puts(" library=");
    address_hex((uintptr_t)wrapper);
    uos_puts("\n");
    return 0;
}
#endif
