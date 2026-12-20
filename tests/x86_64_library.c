#include "user.h"
#if defined(LEAF)
static int value=3;
static int *volatile pointer=&value;
int leaf(int increment) { return *pointer+=increment; }
#elif defined(WRAP)
extern int leaf(int);
int wrapper(int increment) { return leaf(increment)+10; }
#else
extern int wrapper(int);
int app_main(void)
{
    if (wrapper(4)!=17 || wrapper(2)!=19) { return 1; }
    uos_puts("PASS: x86_64 dependent PIE libraries and private relocation state.\n");
    return 0;
}
#endif
