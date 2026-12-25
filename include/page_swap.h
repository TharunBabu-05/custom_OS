#ifndef OUROS_PAGE_SWAP_H
#define OUROS_PAGE_SWAP_H
#include <stdbool.h>
#include <stdint.h>

/* Boot-CPU VM broker only. Slot zero denotes resident backing. */
unsigned page_swap_store(const void *page);
/* Store count (2..16) pages in consecutive disk slots with one write.
 * Returns the first slot (the rest follow it), or 0. */
unsigned page_swap_store_run(const uint64_t *physical, unsigned count);
bool page_swap_available(void);
bool page_swap_has_disk(void);
bool page_swap_is_disk(unsigned slot);
bool page_swap_load(unsigned slot, void *page);
void page_swap_release(unsigned slot);
bool page_swap_command(const char *line, uintptr_t dtb);
/* PMM pages swap itself holds: RAM-tier slots and disk slot records. */
unsigned page_swap_pages(void);
#endif
