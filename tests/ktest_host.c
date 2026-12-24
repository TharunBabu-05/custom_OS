/* Run the in-kernel unit tests (kernel/ktest) natively: the real page
 * allocator over 32 MiB of host memory, the kernel heap on top of it, the
 * RAM filesystem and the scheduler queues. The kernel runs the same suites
 * with the monitor command "ktest". */
#include "heap.h"
#include "ktest.h"
#include "memory.h"
#include "ramfs.h"
#include <stdio.h>
#include <stdlib.h>
#include <windows.h>

enum { RAM_BYTES = 32 << 20 };

static void print(const char *text) { fputs(text, stdout); }

/* The page allocator manages physical addresses below PMM_ADDRESS_LIMIT,
 * and host tests use them as pointers, so reserve RAM low in the address
 * space. */
static void *low_ram(void)
{
    for (uint64_t base = 1ULL << 32; base + RAM_BYTES <= PMM_ADDRESS_LIMIT; base += 1ULL << 30) {
        void *ram = VirtualAlloc((void *)(uintptr_t)base, RAM_BYTES, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
        if (ram) { return ram; }
    }
    return NULL;
}

int main(int argc, char **argv)
{
    void *ram = low_ram();
    struct memory_map map = {.ram = {{(uint64_t)(uintptr_t)ram, RAM_BYTES}}, .ram_count = 1};
    size_t bytes = ram ? memory_pmm_workspace_bytes(&map) : 0;
    void *workspace = bytes ? calloc(1, bytes) : NULL;
    if (!workspace || !pages_init(&map, workspace, bytes) || !heap_init() || ramfs_init("qemu_virt") != FS_OK) {
        fputs("FAIL: cannot set up the page allocator, heap and RAM filesystem\n", stderr);
        return 2;
    }
    struct ktest_result result = ktest_run(argc > 1 ? argv[1] : NULL, print);
    return result.failed || !result.cases;
}
