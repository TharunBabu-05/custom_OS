#ifndef OS_SYSCALL_POLICY_H
#define OS_SYSCALL_POLICY_H
#include <stdbool.h>
#include <stdint.h>
#include "user_abi.h"

/* Architecture-neutral syscall policy shared by the AArch64, x86-64 and RV64
 * kernels (docs/adr/0007-portable-kernel.md, stage 1). Pure decisions only:
 * callers own process lookup, user copies and closing revoked handles. */

/* Permission bits (UOS_ALLOW_*) that a call needs. args are the first six
 * syscall arguments in ABI order. stdout_file says whether descriptor 1 is a
 * file, which makes UOS_SYS_WRITE a file write. */
unsigned syscall_policy_required(uint64_t call,const uint64_t args[6],bool stdout_file);

/* Validate narrowing the allowed permission set to requested: 0 when
 * permitted, UOS_ERROR for unknown bits, UOS_EACCES for any widening. */
int64_t syscall_policy_narrow(unsigned allowed,uint64_t requested);

/* Accepted filter sizes: every earlier fixed-size filter ABI and the current one. */
bool syscall_filter_size_valid(uint64_t bytes);
/* Validate a filter update in full, then merge it: a rule may be added but
 * never changed. Returns 0, UOS_ERROR or UOS_EACCES; on error nothing changes. */
int64_t syscall_filter_merge(struct uos_syscall_filter *current,const struct uos_syscall_filter *update);
/* Rule for one call: 0 allow, 1..UOS_FILTER_ERRNO_MAX return -rule,
 * UOS_FILTER_KILL terminate. Out-of-range calls have no rule. */
unsigned syscall_filter_rule(const struct uos_syscall_filter *filter,uint64_t call);

/* Per-process state for kernels that zero-initialize process slots: the
 * permission bits removed so far (0 means all allowed) and the filter. */
struct syscall_policy {
    unsigned denied;
    struct uos_syscall_filter filter;
};
static inline unsigned syscall_policy_allowed(const struct syscall_policy *policy)
{ return (unsigned)UOS_POLICY_ALL&~policy->denied; }

enum syscall_verdict { SYSCALL_RUN,SYSCALL_RETURN,SYSCALL_KILL };
/* Entry check: filter rule first, then permissions, as on AArch64. On
 * SYSCALL_RETURN, *result holds the value to return to user space. */
enum syscall_verdict syscall_policy_check(const struct syscall_policy *policy,uint64_t call,
                                          const uint64_t args[6],bool stdout_file,int64_t *result);
/* UOS_SYS_POLICY_RESTRICT on permissions. *lost receives the bits removed,
 * so the caller can close handles that would otherwise keep them. */
int64_t syscall_policy_restrict(struct syscall_policy *policy,uint64_t permissions,unsigned *lost);
#endif
