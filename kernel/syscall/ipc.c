#include "../process/process_internal.h"

int64_t syscall_ipc(struct process *p, struct exception_frame *f)
{
    switch (ARCH_SYSCALL_NUMBER(f)) {
        case UOS_SYS_PORT_LISTEN:
        case UOS_SYS_PORT_CONNECT:
        case UOS_SYS_PORT_ACCEPT:
        case UOS_SYS_PORT_CLOSE:
        case UOS_SYS_PORT_LIST: return proc_port_call(p, f);
        case UOS_SYS_IPC_SEND:
        case UOS_SYS_IPC_RECV:
        case UOS_SYS_CHANNEL_SEND:
        case UOS_SYS_CHANNEL_RECV: return proc_ipc_call(p, f);
        case UOS_SYS_EVENT_WAIT: return proc_event_call(p, f);
        case UOS_SYS_TIMER: return proc_timer_call(p, f);
        default: return UOS_ERROR;
    }
}
