#ifndef OUROS_TRACE_SCRIPT_H
#define OUROS_TRACE_SCRIPT_H
/* One-line tracing scripts compiled to verified probe bytecode (task 617):
 *
 *   KIND [if FIELD OP NUMBER] count|sum FIELD|hist FIELD [by FIELD]
 *
 * KIND is a flight tracepoint: syscall irq switch fault rx kswitch reclaim
 * lock. FIELD is code value cpu elapsed caller (caller is the tracepoint's
 * call site, a stack key). OP is == != < >. Without `by` there is one row. */
#include "probe_vm.h"

enum trace_action { TRACE_COUNT, TRACE_SUM, TRACE_HIST };
enum { TRACE_KINDS = 8, TRACE_NO_KEY = PROBE_FIELDS };
struct trace_script {
    unsigned kind, key_field, value_field;
    enum trace_action action;
    struct probe_program program;
};
bool trace_compile(const char *text, struct trace_script *out, const char **error);
const char *trace_kind_name(unsigned kind);
const char *trace_field_name(unsigned field);
#endif
