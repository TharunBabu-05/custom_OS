#include "native_dev.h"
#include "syscall-names.h"
#include <string.h>

static void print_call(const struct uos_trace_event *event)
{
    if (event->call <= UOS_SYS_LAST) {
        printf("%s(", syscall_names[event->call]);
    } else {
        printf("syscall_%llu(", (unsigned long long)event->call);
    }
    for (unsigned i = 0; i < 6; ++i) { printf("%s0x%llx", i ? ", " : "", (unsigned long long)event->args[i]); }
    uos_puts(")");
}

int app_main(void)
{
    struct app_args command = {0};
    char word[APP_ARG_BYTES];
    unsigned argc = (unsigned)uos_argc();
    if (argc < 2) {
        uos_puts("Usage: ustrace PROGRAM [ARGS...]\n");
        return 2;
    }
    for (unsigned i = 1; i < argc; ++i) {
        if (uos_arg(i, word, sizeof(word)) < 0 || !dev_args_add(&command, word)) { return 2; }
    }
    int64_t child = uos_spawn_ex(&command, 60, NULL, UOS_SPAWN_DEBUG | UOS_SPAWN_INHERIT_STREAMS);
    if (child < 0) {
        printf("ustrace: cannot start traced child (%lld)\n", (long long)child);
        return 1;
    }
    uint64_t pid = (uint64_t)child;
    bool good = true;
    for (;;) {
        int64_t state = uos_ptrace(UOS_PTRACE_STATUS, pid, 0, 0);
        if (state == UOS_EOF) { break; }
        if (!state) {
            if (uos_sleep_us(250)) {
                good = false;
                break;
            }
            continue;
        }
        if (state == UOS_DEBUG_SYSCALL_IN || state == UOS_DEBUG_SYSCALL_OUT) {
            struct uos_trace_event event;
            if (uos_ptrace(UOS_PTRACE_EVENT, pid, (uintptr_t)&event, 0)) {
                good = false;
                break;
            }
            if (state == UOS_DEBUG_SYSCALL_OUT) {
                print_call(&event);
                printf(" = %lld <%llu us>\n", (long long)event.result, (unsigned long long)event.elapsed_us);
            } else if (event.call == UOS_SYS_EXIT) {
                print_call(&event);
                uos_puts(" = <no return>\n");
            }
        } else if (state != UOS_DEBUG_ENTRY) {
            printf("ustrace: child stopped with reason %lld\n", (long long)state);
            good = false;
            break;
        }
        if (uos_ptrace(UOS_PTRACE_SYSCALL, pid, 0, 0)) {
            good = false;
            break;
        }
    }
    if (!good) { (void)uos_signal_send(pid, UOS_SIGTERM); }
    int64_t code = uos_wait(pid);
    printf("ustrace: child exit=%lld\n", (long long)code);
    return good && code >= 0 && code <= 255 ? (int)code : 1;
}
