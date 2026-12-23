#include "edf.h"

bool edf_prepare(
    struct edf_task *task, uint64_t now, uint64_t hz, unsigned runtime_us, unsigned deadline_us, unsigned period_us)
{
    if (!runtime_us || runtime_us > deadline_us || deadline_us > period_us || period_us > 10000000 || hz < 1000000 ||
        hz > UINT32_MAX || now > UINT64_MAX - 10 * hz) {
        return false;
    }
    uint64_t runtime = (runtime_us * hz + 999999) / 1000000;
    uint64_t deadline = deadline_us * hz / 1000000, period = period_us * hz / 1000000;
    unsigned density = (unsigned)((runtime * EDF_BANDWIDTH_SCALE + deadline - 1) / deadline);
    if (density > EDF_BANDWIDTH_LIMIT) { return false; }
    *task = (struct edf_task){
        .runtime = runtime,
        .relative_deadline = deadline,
        .period = period,
        .remaining = runtime,
        .deadline = now + deadline,
        .release = now + period,
        .releases = 1,
        .density = density};
    return true;
}

void edf_refresh(struct edf_task *task, uint64_t now, bool runnable)
{
    if (!task->period) { return; }
    if (!task->closed && now >= task->deadline) {
        task->closed = true;
        if (runnable && task->remaining) { ++task->misses; }
    }
    if (now >= task->release) {
        uint64_t start = now - (now - task->release) % task->period;
        task->releases += (start - task->release) / task->period + 1;
        task->release = start + task->period;
        task->deadline = start + task->relative_deadline;
        task->closed = now >= task->deadline;
        task->remaining = task->runtime;
    }
}

void edf_charge(struct edf_task *task, uint64_t elapsed)
{
    if (!task->remaining || !task->period) { return; }
    if (elapsed >= task->remaining) {
        task->remaining = 0;
        ++task->throttles;
    } else {
        task->remaining -= elapsed;
    }
}
