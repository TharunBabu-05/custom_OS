#include "wasi.h"
void _start(void)
{
    put("hello from wasm32-wasi\n");
    proc_exit(0);
}
