#ifndef OS_PAGE_BUDGET_H
#define OS_PAGE_BUDGET_H
#include <stdbool.h>
#include <stdint.h>

struct page_budget {
    unsigned limit, used, peak;
    uint64_t refused;
};
/* A zero limit lets the physical allocator enforce capacity. */
bool page_budget_allows(const struct page_budget *, unsigned old_charge, unsigned new_charge);
unsigned page_budget_remaining(const struct page_budget *);
bool page_budget_resize(struct page_budget *, unsigned *charge, unsigned pages);
uint64_t page_budget_oom_score(unsigned charge, unsigned heap_pages, unsigned resident_pages);
bool page_budget_oom_prefer(uint64_t score, uint64_t pid, uint64_t best_score, uint64_t best_pid);
#endif
