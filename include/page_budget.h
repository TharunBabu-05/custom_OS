#ifndef OS_PAGE_BUDGET_H
#define OS_PAGE_BUDGET_H
#include <stdbool.h>
#include <stdint.h>

struct page_budget { unsigned limit,used,peak;uint64_t refused; };
/* A zero limit lets the physical allocator enforce capacity. */
bool page_budget_allows(const struct page_budget *,unsigned old_charge,unsigned new_charge);
bool page_budget_resize(struct page_budget *,unsigned *charge,unsigned pages);
#endif
