/* Kernel coverage map and monitor command (task 618); see include/kcov.h.
 * Never instrumented itself. */
#include "kcov.h"
#include "console.h"
#include "namespace.h"

#ifdef OUROS_KCOV
extern char __text_start[], __text_end[];
/* In the NOLOAD retained section: boot does not clear it and kernel.bin does
 * not carry it, so a warm reset inside one QEMU run keeps the earlier boot's
 * blocks. QEMU starts with zeroed RAM. */
uint8_t kcov_map[KCOV_TEXT_MAX / 4 / 8] __attribute__((section(".crash_retained"), aligned(64)));
static volatile bool kcov_on;
static uint64_t kcov_new; /* bits set so far */

void kcov_enable(void) { kcov_on = true; }

void __sanitizer_cov_trace_pc(void);
void __sanitizer_cov_trace_pc(void)
{
    if (!kcov_on) { return; }
    uintptr_t offset = (uintptr_t)__builtin_return_address(0) - (uintptr_t)__text_start;
    if (offset >= KCOV_TEXT_MAX) { return; }
    uintptr_t slot = offset >> 2;
    uint8_t bit = (uint8_t)(1u << (slot & 7));
    /* Bits are only ever set, so a plain read first keeps hot blocks cheap. */
    if (!(__atomic_load_n(&kcov_map[slot >> 3], __ATOMIC_RELAXED) & bit) &&
        !(__atomic_fetch_or(&kcov_map[slot >> 3], bit, __ATOMIC_RELAXED) & bit)) {
        __atomic_fetch_add(&kcov_new, 1, __ATOMIC_RELAXED);
    }
}
uint64_t kcov_blocks(void) { return __atomic_load_n(&kcov_new, __ATOMIC_RELAXED); }
#else
uint8_t kcov_map[1];
void kcov_enable(void) {}
uint64_t kcov_blocks(void) { return 0; }
#endif

void kcov_proc(struct proc_output *out)
{
    proc_text(out, "blocks ");
    proc_number(out, kcov_blocks(), 10, 0);
#ifdef OUROS_KCOV
    proc_text(out, "\nenabled 1\n");
#else
    proc_text(out, "\nenabled 0\n");
#endif
}

bool kcov_command(const char *line)
{
    const char *word = "kcov";
    while (*word && *line == *word) {
        ++line;
        ++word;
    }
    if (*word || *line) { return false; }
#ifdef OUROS_KCOV
    uint64_t hit = 0;
    uintptr_t bytes = ((uintptr_t)__text_end - (uintptr_t)__text_start) / 32 + 1;
    if (bytes > sizeof(kcov_map)) { bytes = sizeof(kcov_map); }
    for (uintptr_t i = 0; i < bytes; ++i) {
        for (unsigned v = kcov_map[i]; v; v &= v - 1) { ++hit; } /* no libgcc popcount */
    }
    console_write("KCOV on blocks_hit=");
    console_u64(hit);
    console_write(" map=");
    console_hex((uintptr_t)kcov_map);
    console_write(" bytes=");
    console_u64(bytes);
    console_write("\n");
#else
    console_write("KCOV off: build with scripts/build.ps1 -KernelCoverage\n");
#endif
    return true;
}
