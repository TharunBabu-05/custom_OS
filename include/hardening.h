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
#endif
