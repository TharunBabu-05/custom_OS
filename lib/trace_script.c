/* The tracing script compiler (task 617). The probe verifier, not this
 * compiler, is the safety boundary: every program is verified after it is
 * generated, exactly as loaded bytecode is. */
#include "trace_script.h"

static const char *const kinds[TRACE_KINDS] = {"syscall", "irq",  "switch", "fault", "rx",   "kswitch",
                                               "reclaim", "lock", "exec",   "file",  "priv", "net"};
static const struct {
    const char *name;
    unsigned field;
} fields[] = {
    {"code", PROBE_CODE},
    {"value", PROBE_VALUE},
    {"cpu", PROBE_CPU},
    {"elapsed", PROBE_ELAPSED},
    {"caller", PROBE_CALLER}};

const char *trace_kind_name(unsigned kind) { return kind < TRACE_KINDS ? kinds[kind] : "?"; }
const char *trace_field_name(unsigned field)
{
    for (unsigned i = 0; i < sizeof(fields) / sizeof(fields[0]); ++i) {
        if (fields[i].field == field) { return fields[i].name; }
    }
    return field == TRACE_NO_KEY ? "none" : "?";
}

static bool same(const char *a, unsigned n, const char *b)
{
    unsigned i = 0;
    for (; i < n && b[i] && a[i] == b[i]; ++i) {}
    return i == n && !b[i];
}
/* The next space-separated word; *n is its length, 0 at the end. */
static const char *word(const char **text, unsigned *n)
{
    const char *p = *text;
    while (*p == ' ') { ++p; }
    const char *start = p;
    while (*p && *p != ' ') { ++p; }
    *n = (unsigned)(p - start);
    *text = p;
    return start;
}
static bool field(const char *w, unsigned n, unsigned *out)
{
    for (unsigned i = 0; i < sizeof(fields) / sizeof(fields[0]); ++i) {
        if (same(w, n, fields[i].name)) {
            *out = fields[i].field;
            return true;
        }
    }
    return false;
}
static bool number(const char *w, unsigned n, uint32_t *out)
{
    uint64_t v = 0;
    unsigned i = 0, base = 10;
    if (n > 2 && w[0] == '0' && (w[1] == 'x' || w[1] == 'X')) {
        base = 16;
        i = 2;
    }
    if (i == n) { return false; }
    for (; i < n; ++i) {
        char c = w[i];
        unsigned d = c >= '0' && c <= '9'        ? (unsigned)(c - '0')
            : base == 16 && c >= 'a' && c <= 'f' ? (unsigned)(c - 'a' + 10)
            : base == 16 && c >= 'A' && c <= 'F' ? (unsigned)(c - 'A' + 10)
                                                 : 99;
        if (d >= base) { return false; }
        v = v * base + d;
        if (v > UINT32_MAX) { return false; }
    }
    *out = (uint32_t)v;
    return true;
}
static void emit(struct probe_program *p, uint8_t op, uint8_t dst, uint8_t src, uint32_t imm)
{ p->code[p->count++] = (struct probe_instruction){op, dst, src, 0, imm}; }

bool trace_compile(const char *text, struct trace_script *out, const char **error)
{
    const char *why = "empty script";
    struct trace_script s = {.key_field = TRACE_NO_KEY};
    unsigned n;
    const char *w = word(&text, &n);
    unsigned kind = 0;
    while (kind < TRACE_KINDS && !same(w, n, kinds[kind])) { ++kind; }
    if (!n) { goto fail; }
    why = "unknown tracepoint";
    if (kind == TRACE_KINDS) { goto fail; }
    s.kind = kind;
    w = word(&text, &n);
    bool filtered = same(w, n, "if");
    unsigned filter_field = 0;
    uint8_t filter_op = 0;
    uint32_t filter_value = 0;
    if (filtered) {
        why = "if needs FIELD OP NUMBER";
        w = word(&text, &n);
        if (!field(w, n, &filter_field)) { goto fail; }
        w = word(&text, &n);
        filter_op = same(w, n, "==") ? PROBE_EQ
            : same(w, n, "!=")       ? PROBE_NE
            : same(w, n, "<")        ? PROBE_LT
            : same(w, n, ">")        ? PROBE_GT
                                     : 0;
        if (!filter_op) { goto fail; }
        w = word(&text, &n);
        if (!number(w, n, &filter_value)) { goto fail; }
        w = word(&text, &n);
    }
    why = "expected count, sum FIELD or hist FIELD";
    if (same(w, n, "count")) {
        s.action = TRACE_COUNT;
    } else if (same(w, n, "sum") || same(w, n, "hist")) {
        s.action = same(w, n, "sum") ? TRACE_SUM : TRACE_HIST;
        w = word(&text, &n);
        if (!field(w, n, &s.value_field)) { goto fail; }
    } else {
        goto fail;
    }
    w = word(&text, &n);
    if (n) {
        why = "by needs a FIELD";
        if (!same(w, n, "by")) {
            why = "unexpected words after the action";
            goto fail;
        }
        w = word(&text, &n);
        if (!field(w, n, &s.key_field)) { goto fail; }
        w = word(&text, &n);
        why = "unexpected words after the key";
        if (n) { goto fail; }
    }
    /* r0 filter, r1 key, r2 value; the filter jumps to the final exit. */
    struct probe_program *p = &s.program;
    unsigned jump = 0;
    if (filtered) {
        emit(p, PROBE_CONTEXT, 0, 0, filter_field);
        emit(p, filter_op, 0, 0, filter_value);
        jump = p->count;
        emit(p, PROBE_JZ, 0, 0, 0);
    }
    if (s.key_field == TRACE_NO_KEY) {
        emit(p, PROBE_IMM, 1, 0, 0);
    } else {
        emit(p, PROBE_CONTEXT, 1, 0, s.key_field);
    }
    if (s.action == TRACE_COUNT) {
        emit(p, PROBE_MAP_COUNT, 0, 1, 0);
    } else {
        emit(p, PROBE_CONTEXT, 2, 0, s.value_field);
        emit(p, s.action == TRACE_SUM ? PROBE_MAP_SUM : PROBE_MAP_HIST, 2, 1, 0);
    }
    if (filtered) { p->code[jump].imm = p->count; }
    emit(p, PROBE_EXIT, 0, 0, 0);
    why = "the verifier refused the program";
    if (!probe_verify(p)) { goto fail; }
    *out = s;
    if (error) { *error = NULL; }
    return true;
fail:
    if (error) { *error = why; }
    return false;
}
