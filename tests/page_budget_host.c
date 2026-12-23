#include "host_assert.h"
#include "page_budget.h"
#include <limits.h>
#include <stdio.h>

int main(void)
{
    struct page_budget budget = {.limit = 16}, service = {.limit = 1};
    unsigned first = 0, second = 0, configured = 0;
    assert(page_budget_resize(&budget, &first, 10) && budget.used == 10 && budget.peak == 10);
    assert(page_budget_resize(&budget, &second, 6) && budget.used == 16 && budget.peak == 16);
    assert(!page_budget_resize(&budget, &first, 11) && first == 10 && budget.used == 16 && budget.refused == 1);
    assert(page_budget_resize(&service, &configured, 1) && service.used == 1 && budget.used == 16);
    assert(page_budget_resize(&budget, &second, 0) && budget.used == 10 && budget.peak == 16);
    assert(page_budget_resize(&budget, &first, 16) && budget.used == 16 && budget.peak == 16);
    assert(page_budget_resize(&budget, &first, 0) && !budget.used && service.used == 1);
    assert(page_budget_resize(&service, &configured, 0) && !service.used);

    budget.limit = 0;
    assert(page_budget_resize(&budget, &first, UINT_MAX) && budget.peak == UINT_MAX);
    assert(!page_budget_resize(&budget, &second, 1) && budget.used == UINT_MAX && !second);
    assert(page_budget_resize(&budget, &first, 0) && !budget.used);
    assert(!page_budget_allows(&budget, 1, 0));
    budget.limit = 16;
    assert(page_budget_resize(&budget, &first, 12));
    assert(page_budget_resize(&budget, &second, 4));
    budget.limit = 6;
    assert(page_budget_remaining(&budget) == 0);
    assert(page_budget_resize(&budget, &first, 10) && budget.used == 14);
    assert(!page_budget_resize(&budget, &second, 5));
    assert(page_budget_resize(&budget, &first, 0) && budget.used == 4);
    assert(page_budget_remaining(&budget) == 2);
    assert(page_budget_resize(&budget, &second, 6) && budget.used == 6);
    budget.refused = UINT64_MAX;
    assert(!page_budget_resize(&budget, &second, 7) && budget.refused == UINT64_MAX);
    assert(page_budget_resize(&budget, &second, 0));
    puts("PASS: separate budgets, charge replacement, refusal preservation, reclaim and overflow protection.");
    uint64_t score = page_budget_oom_score(30, 6, 16);
    assert(score == 52 && page_budget_oom_score(UINT_MAX, UINT_MAX, UINT_MAX) == 3ULL * UINT_MAX);
    assert(page_budget_oom_prefer(score, 18, 0, 0));
    assert(page_budget_oom_prefer(score, 18, score - 1, 1));
    assert(page_budget_oom_prefer(score, 18, score, 19));
    assert(!page_budget_oom_prefer(score, 18, score, 17));
    puts("PASS: OOM scores favor charged resident memory and break ties by oldest PID.");
    return 0;
}
