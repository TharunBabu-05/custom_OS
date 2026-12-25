#include "hardening.h"
#include "console.h"
#include "cpu.h"
#include "dt_property.h"
#include "irq.h"
#include "mmu.h"
#include "heap.h"
#include "rng200.h"
#include "smp.h"
#include <string.h>

uint64_t __stack_chk_guard;
uint64_t boot_stack_guard;
uint64_t worker_stack_guards[SMP_WORKER_LIMIT];
/* Page-aligned objects only have an accessible prefix. Its length encodes all
 * shadow bytes for the page, including the final partial 8-byte granule. */
static uint16_t shadow[MMU_HEAP_SIZE / PAGE_SIZE];
static uint64_t seed;
/* The RNG driver is not running at boot, so early guards come from the seed.
 * Without the firmware's /chosen/rng-seed that seed is only the timer and an
 * address, which an attacker can guess. Count such guards so boot can say so. */
static bool firmware_seeded;
static unsigned weak_guards;

uint64_t hardening_guard(void)
{
    uint64_t sample;
    if (platform_random_bytes(&sample, sizeof(sample)) != BLOCK_OK) {
        uint64_t flags = irq_save();
        sample = seed += 0x9e3779b97f4a7c15ULL;
        sample ^= timer_ticks();
        if (!firmware_seeded) { ++weak_guards; }
        irq_restore(flags);
    }
    sample = (sample ^ (sample >> 30)) * 0xbf58476d1ce4e5b9ULL;
    sample = (sample ^ (sample >> 27)) * 0x94d049bb133111ebULL;
    sample = (sample ^ (sample >> 31)) & ~255ULL;
    return sample ? sample : 0x100;
}

/* FEAT_RNG: ID_AA64ISAR0_EL1.RNDR (bits 63:60) reports RNDR, which clears
 * PSTATE.Z on success. */
static bool cpu_random64(uint64_t *value)
{
#if defined(__aarch64__) && !defined(OUROS_ARCH_STUB) && !__STDC_HOSTED__
    uint64_t isar0;
    __asm__ volatile("mrs %0, id_aa64isar0_el1" : "=r"(isar0));
    if (!(isar0 >> 60)) { return false; }
    uint64_t ok;
    __asm__ volatile("mrs %0, s3_3_c2_c4_0\n\tcset %1, ne" : "=r"(*value), "=r"(ok)::"cc");
    return ok;
#else
    (void)value;
    return false;
#endif
}

uint64_t hardening_kaslr_entropy(const char **source)
{
    uint64_t sample;
    if (cpu_random64(&sample)) {
        *source = "rndr";
    } else {
        uint64_t flags = irq_save();
        sample = seed += 0x9e3779b97f4a7c15ULL;
        sample ^= timer_ticks();
        irq_restore(flags);
        *source = firmware_seeded ? "rng-seed" : "timer";
    }
    sample = (sample ^ (sample >> 30)) * 0xbf58476d1ce4e5b9ULL;
    sample = (sample ^ (sample >> 27)) * 0x94d049bb133111ebULL;
    return sample ^ (sample >> 31);
}

void hardening_bootstrap(uintptr_t dtb)
{
    seed = timer_ticks() ^ (uintptr_t)&seed;
    const unsigned char *entropy;
    uint32_t bytes;
    if (dtb && dt_property((const void *)dtb, 0x200000, "/chosen", "rng-seed", &entropy, &bytes) && bytes >= 8) {
        uint64_t random;
        memcpy(&random, entropy, sizeof(random));
        seed ^= random;
        firmware_seeded = random != 0;
    }
    __stack_chk_guard = hardening_guard();
    boot_stack_guard = hardening_guard();
    for (unsigned i = 0; i < SMP_WORKER_LIMIT; ++i) { worker_stack_guards[i] = hardening_guard(); }
}

unsigned hardening_weak_guards(void)
{
    uint64_t flags = irq_save();
    unsigned count = weak_guards;
    irq_restore(flags);
    return count;
}

static void failure_at(const char *message, uintptr_t address, uintptr_t pc) __attribute__((noreturn));
static void failure_at(const char *message, uintptr_t address, uintptr_t pc)
{
    irq_fatal_stop();
    console_write(message);
    console_hex(address);
    if (pc) {
        console_write(" pc=");
        console_hex(pc);
    }
    console_write("\n");
    cpu_halt();
    for (;;) {}
}

static void failure(const char *message, uintptr_t address) __attribute__((noreturn));
static void failure(const char *message, uintptr_t address) { failure_at(message, address, 0); }

void __stack_chk_fail(void);
void __stack_chk_fail(void)
{ failure("FATAL: kernel stack canary changed at ", (uintptr_t)__builtin_return_address(0)); }

void hardening_shadow(uintptr_t base, unsigned pages, size_t accessible)
{
    size_t index = (base - MMU_HEAP_BASE) / PAGE_SIZE;
    for (unsigned i = 0; i < pages; ++i) {
        unsigned valid = accessible < PAGE_SIZE ? (unsigned)accessible : PAGE_SIZE;
        __atomic_store_n(&shadow[index + i], (uint16_t)valid, __ATOMIC_RELEASE);
        accessible -= valid;
    }
}

/* pc is the instrumented access that called the ASAN hook, for the report. */
static void check_at(const void *p, size_t bytes, bool write, uintptr_t pc)
{
    uintptr_t address = (uintptr_t)p;
    if (!bytes || address < MMU_HEAP_BASE || address - MMU_HEAP_BASE >= MMU_HEAP_SIZE) { return; }
    while (bytes) {
        size_t index = (address - MMU_HEAP_BASE) / PAGE_SIZE, offset = address % PAGE_SIZE;
        size_t count = PAGE_SIZE - offset;
        if (count > bytes) { count = bytes; }
        if (index >= MMU_HEAP_SIZE / PAGE_SIZE || offset + count > __atomic_load_n(&shadow[index], __ATOMIC_ACQUIRE)) {
            failure_at(write ? "KASAN-lite: poisoned write at " : "KASAN-lite: poisoned read at ", address, pc);
        }
        address += count;
        bytes -= count;
    }
}

void hardening_check(const void *p, size_t bytes, bool write)
{ check_at(p, bytes, write, (uintptr_t)__builtin_return_address(0)); }

#define ASAN_CALLBACKS(size) \
    void __asan_load##size##_noabort(uintptr_t p) \
    { check_at((void *)p, size, false, (uintptr_t)__builtin_return_address(0)); } \
    void __asan_store##size##_noabort(uintptr_t p) \
    { check_at((void *)p, size, true, (uintptr_t)__builtin_return_address(0)); }
ASAN_CALLBACKS(1)
ASAN_CALLBACKS(2)
ASAN_CALLBACKS(4)
ASAN_CALLBACKS(8)
ASAN_CALLBACKS(16)
void __asan_loadN_noabort(uintptr_t p, size_t bytes)
{ check_at((void *)p, bytes, false, (uintptr_t)__builtin_return_address(0)); }
void __asan_storeN_noabort(uintptr_t p, size_t bytes)
{ check_at((void *)p, bytes, true, (uintptr_t)__builtin_return_address(0)); }
void __asan_handle_no_return(void);
void __asan_handle_no_return(void) {} /* Stack shadow is disabled. */

/* This object is the uninstrumented runtime. Keep deliberate test probes in
 * a regular instrumented object so they exercise compiler callbacks. */
extern void hardening_probe(volatile unsigned char *, unsigned);
extern unsigned hardening_canary_probe(void);
static bool unmapped(uintptr_t address)
{
    uint64_t translation;
    __asm__ volatile("at s1e1r,%1; isb; mrs %0,par_el1" : "=r"(translation) : "r"(address) : "memory");
    return (translation & 1) != 0;
}

static bool equal(const char *a, const char *b)
{
    while (*a && *a == *b) {
        ++a;
        ++b;
    }
    return *a == *b;
}

bool hardening_command(const char *command)
{
    if (equal(command, "canarycheck")) {
        (void)hardening_canary_probe();
        console_write("FAIL: stack canary did not trap.\n");
        return true;
    }
    bool uaf = equal(command, "kasanuaf"), overflow = equal(command, "kasanoverflow");
    if (!uaf && !overflow && !equal(command, "guardedfree")) { return false; }
    unsigned char *object = kmalloc(9);
    if (!object) {
        console_write("Hardening test could not allocate.\n");
        return true;
    }
    if (overflow) {
        hardening_probe(object, 9);
    } else {
        uintptr_t saved = (uintptr_t)object;
        bool guards = unmapped(saved - 1) && unmapped(saved + PAGE_SIZE);
        (void)kfree(object);
        if (uaf) {
            hardening_probe((void *)saved, 0);
        } else {
            void *replacement = kmalloc(9);
            bool clean = replacement && (uintptr_t)replacement != saved && guards && unmapped(saved);
            if (kfree(replacement) && clean) {
                console_write("PASS: freed kernel heap VA is unmapped with both guard pages intact.\n");
                return true;
            }
        }
    }
    console_write("FAIL: memory hardening test did not trap.\n");
    return true;
}
