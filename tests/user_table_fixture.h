#ifndef TEST_USER_TABLE_FIXTURE_H
#define TEST_USER_TABLE_FIXTURE_H
#include "host_assert.h"
#include "user_mmu.h"

enum { TABLE_FIXTURE_PAGES = 24 };
static _Alignas(PAGE_SIZE) uint64_t table_storage[TABLE_FIXTURE_PAGES][512];
static bool table_live[TABLE_FIXTURE_PAGES];
static unsigned table_allocations, table_fail_on;

static bool take_table(struct user_table_page *out)
{
    if (++table_allocations == table_fail_on) { return false; }
    for (unsigned i = 0; i < TABLE_FIXTURE_PAGES; ++i) {
        if (!table_live[i]) {
            table_live[i] = true;
            *out = (struct user_table_page){0x100000 + (uint64_t)i * 2 * PAGE_SIZE, table_storage[i]};
            return true;
        }
    }
    return false;
}

static bool drop_table(uint64_t physical)
{
    assert(physical >= 0x100000 && !((physical - 0x100000) % (2 * PAGE_SIZE)));
    unsigned i = (unsigned)((physical - 0x100000) / (2 * PAGE_SIZE));
    assert(i < TABLE_FIXTURE_PAGES && table_live[i]);
    table_live[i] = false;
    return true;
}

static const struct user_table_ops table_ops = {take_table, drop_table};
#endif
