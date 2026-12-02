#include "page_budget.h"
#include <limits.h>

bool page_budget_allows(const struct page_budget *budget,unsigned old_charge,unsigned new_charge)
{
    if (old_charge>budget->used) { return false; }
    unsigned others=budget->used-old_charge;
    unsigned limit=budget->limit ? budget->limit : UINT_MAX;
    return others<=limit && new_charge<=limit-others;
}

bool page_budget_resize(struct page_budget *budget,unsigned *charge,unsigned pages)
{
    if (!page_budget_allows(budget,*charge,pages)) {
        ++budget->refused;
        return false;
    }
    budget->used=budget->used-*charge+pages;
    *charge=pages;
    if (budget->used>budget->peak) { budget->peak=budget->used; }
    return true;
}
