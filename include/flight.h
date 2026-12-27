#ifndef OUROS_FLIGHT_H
#define OUROS_FLIGHT_H
#include "probe_vm.h"
enum flight_kind {
    FLIGHT_SYSCALL,
    FLIGHT_IRQ,
    FLIGHT_SWITCH,
    FLIGHT_FAULT,
    FLIGHT_RX,
    FLIGHT_KERNEL_SWITCH,
    FLIGHT_RECLAIM, /* task 560: code 0 direct, 1 background; value pages freed */
    FLIGHT_LOCK, /* task 560: a contended lock; code lock address, value CPU slot */
    /* Task 597, from the security monitor; code is the PID. */
    FLIGHT_EXEC, /* value 0 */
    FLIGHT_FILE, /* value: read, write and create bits */
    FLIGHT_PRIV, /* value: the effective UID asked for */
    FLIGHT_NET /* value: the port */
};
extern unsigned flight_recording, flight_probes, flight_scripts;
/* True while the trace ring records or a tracing script watches any
 * tracepoint (task 617): callers then report their events. */
static inline bool flight_active(void)
{
    return (__atomic_load_n(&flight_recording, __ATOMIC_RELAXED) |
            __atomic_load_n(&flight_scripts, __ATOMIC_RELAXED)) != 0;
}
static inline bool flight_ring_active(void) { return __atomic_load_n(&flight_recording, __ATOMIC_RELAXED) != 0; }
static inline bool flight_hook_active(unsigned hook)
{ return (__atomic_load_n(&flight_probes, __ATOMIC_RELAXED) & (1u << hook)) != 0; }
void flight_record(unsigned kind, uint64_t tick, uint64_t code, uint64_t value, uint64_t elapsed);
void flight_sample(unsigned hook, uint64_t code, uint64_t value);
void flight_syscall(uint64_t code, uint64_t begin);
void flight_preempt(bool kernel);
void flight_rx(unsigned type, size_t bytes);
struct flight_marker {
    uint64_t tick, kind, code, value, cpu;
};
unsigned flight_recent(struct flight_marker *, unsigned capacity);
bool flight_command(const char *line);
#endif
