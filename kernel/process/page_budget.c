#include "page_budget.h"
#include <limits.h>

unsigned page_budget_remaining(const struct page_budget *budget)
{
    unsigned limit = budget->limit ? budget->limit : UINT_MAX;
    return budget->used >= limit ? 0 : limit - budget->used;
}

bool page_budget_allows(const struct page_budget *budget, unsigned old_charge, unsigned new_charge)
{
    if (old_charge > budget->used) { return false; }
    /* Always permit unchanged charges and reclamation after a limit is
     * lowered below current usage. Only increases consume new capacity. */
    if (new_charge <= old_charge) { return true; }
    unsigned others = budget->used - old_charge;
    unsigned limit = budget->limit ? budget->limit : UINT_MAX;
    return others <= limit && new_charge <= limit - others;
}

bool page_budget_resize(struct page_budget *budget, unsigned *charge, unsigned pages)
{
    if (!page_budget_allows(budget, *charge, pages)) {
        if (budget->refused != UINT64_MAX) { ++budget->refused; }
        return false;
    }
    budget->used = budget->used - *charge + pages;
    *charge = pages;
    if (budget->used > budget->peak) { budget->peak = budget->used; }
    return true;
}

uint64_t page_budget_oom_score(unsigned charge, unsigned heap_pages, unsigned resident_pages)
{ return (uint64_t)charge + heap_pages + resident_pages; }

bool page_budget_oom_prefer(uint64_t score, uint64_t pid, uint64_t best_score, uint64_t best_pid)
{ return !best_pid || score > best_score || (score == best_score && pid < best_pid); }
