#ifndef OUROS_HARDENING_H
#define OUROS_HARDENING_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Stack guards drawn without a hardware RNG or firmware rng-seed. */
unsigned hardening_weak_guards(void);
/* Boot entropy for kernel layout randomization (task 538): RNDR when the CPU
 * has FEAT_RNG, otherwise the stack-guard seed. *source names which, and is
 * "timer" when no firmware rng-seed made the seed hard to guess. */
uint64_t hardening_kaslr_entropy(const char **source);

#ifdef OUROS_DEBUG_MEMORY
extern uint64_t boot_stack_guard, worker_stack_guards[];
void hardening_bootstrap(uintptr_t dtb);
uint64_t hardening_guard(void);
void hardening_shadow(uintptr_t base, unsigned pages, size_t accessible);
void hardening_check(const void *p, size_t bytes, bool write);
bool hardening_command(const char *command);
#endif

#ifdef OUROS_KCSAN
/* Data race detector (task 566, -DataRaces): kcsaninfo and kcsantest. */
bool races_command(const char *command);
#endif

#ifdef OUROS_KASAN_FULL
/* Whole-kernel address sanitizer (task 565), QEMU -DebugMemory builds. One
 * shadow byte describes 8 bytes of RAM at KASAN_SHADOW_OFFSET + address / 8,
 * so the shadow of RAM at KASAN_RAM_BASE starts at KASAN_SHADOW_BASE: above
 * the image and above the DTB that QEMU loads at 0x42000000 for the
 * handoff-test image. Compiled stack redzones write it inline, registered
 * globals and freed pages poison it, and the heap keeps its page shadow.
 * Page and heap allocations record a backtrace. scripts/build.ps1 passes the
 * same offset to -fasan-shadow-offset. */
#define KASAN_RAM_BASE 0x40000000ULL
#define KASAN_SHADOW_OFFSET 0x3a200000ULL
#define KASAN_SHADOW_BASE (KASAN_SHADOW_OFFSET + KASAN_RAM_BASE / 8)
/* Bytes to reserve at KASAN_SHADOW_BASE for this much RAM. */
uint64_t hardening_kasan_bytes(uint64_t ram_bytes);
/* After the reservation: clear the tracking tables and register globals. */
void hardening_kasan_init(uint64_t ram_bytes);
/* Bytes reserved at KASAN_SHADOW_BASE, or 0 before init. The MMU maps them
 * write-back: fake stack frames hold lock words and atomics. */
uint64_t hardening_kasan_reserved(void);
/* The page allocator's frame transitions (kernel/memory/pages.c). */
void hardening_pages(uint64_t page, unsigned count, bool allocated);
void hardening_page_bad_free(uint64_t page);
/* The debug heap's object transitions (kernel/memory/heap.c). */
void hardening_heap_object(uintptr_t base, bool allocated);
void hardening_heap_bad_free(uintptr_t base);
/* Copy raw memory (a crash dump of a stack) without checking redzones. */
void hardening_copy_raw(void *destination, const void *source, size_t bytes);
#endif
#endif
