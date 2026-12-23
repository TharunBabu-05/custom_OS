#ifndef OUROS_PAGE_SWAP_H
#define OUROS_PAGE_SWAP_H
#include <stdbool.h>
#include <stdint.h>

/* Boot-CPU VM broker only. Slot zero denotes resident backing. */
unsigned page_swap_store(const void *page);
bool page_swap_available(void);
bool page_swap_has_disk(void);
bool page_swap_is_disk(unsigned slot);
bool page_swap_load(unsigned slot, void *page);
void page_swap_release(unsigned slot);
bool page_swap_command(const char *line, uintptr_t dtb);
#endif
