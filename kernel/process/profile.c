/* Sampling profiler (task 606).
 *
 * A debugger (uprof) starts profiling its stopped debug child with
 * UOS_PTRACE_PROFILE. Every timer interrupt that preempts one of the
 * child's threads in user mode then records the interrupted pc, its link
 * register (a leaf function keeps its return address only there) and up to
 * UOS_PROFILE_DEPTH - 2 return addresses found by following the user
 * frame-pointer chain. The walk reads only pages that are already mapped
 * (no fault is taken on the child's behalf) and stops at the first frame
 * record that is misaligned, not above the previous one, or unmapped.
 * Samples stay readable with UOS_PTRACE_SAMPLES after the child exits,
 * until its parent reaps it. */
#include "process_internal.h"

struct proc_profile {
    uint32_t count, dropped;
    uint64_t pcs[UOS_PROFILE_SAMPLES][UOS_PROFILE_DEPTH];
};

bool proc_profile_start(struct process *child)
{
    struct process *space = proc_address_space(child);
    if (space->profile) { return true; }
    space->profile = kvmalloc(sizeof(*space->profile));
    return space->profile != NULL;
}

static bool user_word(const struct process *p, uint64_t address, uint64_t *out)
{
    struct user_translation row;
    if ((address & 7) || !process_translation(p, address, &row)) { return false; }
    proc_copy(out, (const void *)(uintptr_t)row.physical, sizeof(*out));
    return true;
}

void proc_profile_sample(struct process *p, const struct exception_frame *f)
{
    struct process *space = proc_address_space(p);
    struct proc_profile *profile = space ? space->profile : NULL;
    if (!profile || !arch_frame_to_user(f)) { return; }
    if (profile->count >= UOS_PROFILE_SAMPLES) {
        ++profile->dropped;
        return;
    }
    uint64_t *out = profile->pcs[profile->count++];
    proc_zero(out, sizeof(profile->pcs[0]));
    out[0] = arch_frame_pc(f);
    out[1] = arch_frame_link(f);
    uint64_t fp = arch_frame_fp(f);
    for (unsigned depth = 2; depth < UOS_PROFILE_DEPTH && fp; ++depth) {
        uint64_t next, back;
        if (!user_word(space, fp + (uint64_t)(int64_t)ARCH_FRAME_RECORD_NEXT, &next) ||
            !user_word(space, fp + (uint64_t)(int64_t)ARCH_FRAME_RECORD_RETURN, &back) || !back) {
            break;
        }
        out[depth] = back;
        if (next <= fp) { break; }
        fp = next;
    }
}

int64_t proc_profile_copy(struct process *parent, struct process *child, uint64_t address, uint64_t records)
{
    const struct proc_profile *profile = proc_address_space(child)->profile;
    if (!profile) { return UOS_ERROR; }
    uint64_t count = profile->count < records ? profile->count : records;
    size_t bytes = (size_t)count * sizeof(profile->pcs[0]);
    if (count && !proc_user_range(parent, address, bytes, true)) { return UOS_EFAULT; }
    if (count) { proc_user_copy(parent, address, (void *)(uintptr_t)profile->pcs, bytes, true); }
    return (int64_t)count;
}

void proc_profile_free(struct process *p)
{
    (void)kfree(p->profile);
    p->profile = NULL;
}
