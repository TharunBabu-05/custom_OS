#ifndef OS_EDF_H
#define OS_EDF_H
#include <stdbool.h>
#include <stdint.h>

enum { EDF_BANDWIDTH_SCALE = 1000000, EDF_BANDWIDTH_LIMIT = 800000 };
struct edf_task {
    uint64_t runtime, relative_deadline, period;
    uint64_t remaining, deadline, release;
    uint64_t releases, throttles, misses;
    unsigned density, cpu;
    bool closed;
};

bool edf_prepare(
    struct edf_task *, uint64_t now, uint64_t hz, unsigned runtime_us, unsigned deadline_us, unsigned period_us);
void edf_refresh(struct edf_task *, uint64_t now, bool runnable);
void edf_charge(struct edf_task *, uint64_t elapsed);
#endif
