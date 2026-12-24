#include "../process/process_internal.h"

int64_t syscall_vm(struct process *p, struct exception_frame *f)
{
    switch (ARCH_SYSCALL_NUMBER(f)) {
        case UOS_SYS_ALLOC_PAGES:
        case UOS_SYS_FREE_PAGES:
        case UOS_SYS_MEMORY_INFO:
        case UOS_SYS_RESIZE_PAGES:
        case UOS_SYS_MEMORY_PRESSURE: return proc_memory_call(p, f);
        case UOS_SYS_MMAP:
        case UOS_SYS_MUNMAP:
        case UOS_SYS_MPROTECT:
        case UOS_SYS_MSYNC: return proc_general_vm_call(p, f);
        case UOS_SYS_WORD_WAIT:
        case UOS_SYS_WORD_WAKE: return proc_word_call(p, f);
        default: return proc_vm_call(p, f);
    }
}
