/* Twelve seeded memory bugs for `kasantest` (task 565). This object is built
 * with the sanitizer, so every access below goes through the compiler's
 * checks; the runtime in hardening.c reports each one and returns to its
 * driver instead of stopping the kernel. Indexes come from a volatile so the
 * compiler cannot see the bug at build time. */
#include "hardening.h"
#ifdef OUROS_KASAN_FULL
#include "heap.h"
#include "memory.h"

struct kasan_probe {
    void (*run)(void);
    const char *kind;
};

static volatile int one = 1;
static volatile unsigned char sink;
static volatile unsigned char *volatile leaked;
static void *object;
static unsigned char seeded_global[13];
static int seeded_table[5] = {1, 2, 3, 4, 5};

static void heap_overflow_write(void)
{
    volatile unsigned char *p = object = kmalloc(9);
    if (p) { p[8 + one] = 1; }
}

static void heap_overflow_read(void)
{
    volatile unsigned char *p = object = kmalloc(24);
    if (p) { sink = p[24 + 6 * one]; }
}

static void heap_underflow(void)
{
    volatile unsigned char *p = object = kmalloc(16);
    if (p) { sink = p[-one]; }
}

static void heap_use_after_free_read(void)
{
    volatile unsigned char *p = kmalloc(32);
    if (p && kfree((void *)p)) { sink = p[0]; }
}

static void heap_use_after_free_write(void)
{
    volatile unsigned char *p = kmalloc(32);
    if (p && kfree((void *)p)) { p[8 * one] = 2; }
}

static void heap_double_free(void)
{
    void *p = kmalloc(40);
    if (p && kfree(p)) { (void)kfree(p); }
}

static void page_use_after_free(void)
{
    uint64_t physical;
    if (page_alloc(&physical) && page_free(physical)) { ((volatile uint64_t *)(uintptr_t)physical)[one] = 3; }
}

static void page_double_free(void)
{
    uint64_t physical;
    if (page_alloc(&physical) && page_free(physical)) { (void)page_free(physical); }
}

static void global_overflow_write(void) { ((volatile unsigned char *)seeded_global)[12 + one] = 4; }

static void global_overflow_read(void) { sink = (unsigned char)((volatile int *)seeded_table)[4 + one]; }

static void stack_overflow(void)
{
    volatile unsigned char local[16];
    local[0] = 1;
    local[15 + one] = 5;
    sink = local[0];
}

/* The bug is deliberate: the frame's address outlives the call. */
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wdangling-pointer"
static volatile unsigned char *__attribute__((noinline)) returned_frame(void)
{
    volatile unsigned char local[48];
    local[0] = 7;
    leaked = local;
    return leaked;
}
#pragma GCC diagnostic pop

static void stack_use_after_return(void)
{
    volatile unsigned char *p = returned_frame();
    sink = p[one];
}

const struct kasan_probe kasan_probes[] = {
    {heap_overflow_write, "heap-buffer-overflow"},      {heap_overflow_read, "heap-buffer-overflow"},
    {heap_underflow, "heap-buffer-underflow"},          {heap_use_after_free_read, "heap-use-after-free"},
    {heap_use_after_free_write, "heap-use-after-free"}, {heap_double_free, "double-free"},
    {page_use_after_free, "page-use-after-free"},       {page_double_free, "page-double-free"},
    {global_overflow_write, "global-buffer-overflow"},  {global_overflow_read, "global-buffer-overflow"},
    {stack_overflow, "stack-buffer-overflow"},          {stack_use_after_return, "stack-use-after-return"},
};
const unsigned kasan_probe_count = sizeof(kasan_probes) / sizeof(kasan_probes[0]);

/* Objects a contained probe left behind. */
void kasan_probe_cleanup(void)
{
    if (object) { (void)kfree(object); }
    object = NULL;
}
#endif
