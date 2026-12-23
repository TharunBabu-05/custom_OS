#ifndef OUROS_HARDENING_H
#define OUROS_HARDENING_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Stack guards drawn without a hardware RNG or firmware rng-seed. */
unsigned hardening_weak_guards(void);

#ifdef OUROS_DEBUG_MEMORY
extern uint64_t boot_stack_guard, worker_stack_guards[];
void hardening_bootstrap(uintptr_t dtb);
uint64_t hardening_guard(void);
void hardening_shadow(uintptr_t base, unsigned pages, size_t accessible);
void hardening_check(const void *p, size_t bytes, bool write);
bool hardening_command(const char *command);
#endif
#endif
