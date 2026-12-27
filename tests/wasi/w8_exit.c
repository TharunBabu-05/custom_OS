#include "wasi.h"
void _start(void)
{
    put("exiting with 42\n");
    proc_exit(42);
}
