#include "user.h"
#include "libc.h"

static volatile unsigned value = 41;
static volatile unsigned *volatile pointer = &value;

int app_main(void)
{
    unsigned stack = 0;
    int64_t heap = uos_alloc_pages(1);
    if (pointer != &value || *pointer != 41 || heap <= 0) { return 1; }
    *pointer = 42;
    printf("PIE image=%p stack=%p heap=%p\n", (void *)&value, (void *)&stack, (void *)(uintptr_t)heap);
    if (uos_free_pages((void *)(uintptr_t)heap)) { return 2; }
    if (uos_argc() == 1) {
        struct app_args args;
        if (!app_args_parse("/boot/PIECHK.ELF exec", &args)) { return 3; }
        (void)uos_exec(&args);
        return 4;
    }
    uos_puts("PASS: PIE relative relocation, writable globals and exec reset.\n");
    return 0;
}
