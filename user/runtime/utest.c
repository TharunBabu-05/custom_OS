/* utest library (task 689); see utest.h. Self-contained. */
#include "utest.h"

static size_t length(const char *s)
{
    size_t n = 0;
    while (s[n]) { ++n; }
    return n;
}

static void put(struct ut_test *t, const char *data, size_t bytes)
{
    if (!t->output_failed && bytes && !t->write(t->context, data, bytes)) { t->output_failed = true; }
}
static void puts_(struct ut_test *t, const char *s) { put(t, s, length(s)); }

static void put_uint(struct ut_test *t, uint64_t v)
{
    char digits[24];
    unsigned at = sizeof(digits);
    do {
        digits[--at] = (char)('0' + v % 10);
        v /= 10;
    } while (v);
    put(t, digits + at, sizeof(digits) - at);
}

static void put_int(struct ut_test *t, int64_t v)
{
    if (v < 0) {
        puts_(t, "-");
        put_uint(t, (uint64_t)0 - (uint64_t)v);
    } else {
        put_uint(t, (uint64_t)v);
    }
}

static void put_hex(struct ut_test *t, unsigned byte)
{
    const char *hex = "0123456789abcdef";
    char text[4] = {'0', 'x', hex[byte >> 4 & 15], hex[byte & 15]};
    put(t, text, 4);
}

/* A string in double quotes, at most 64 bytes, with other bytes than
 * printable ASCII as \xNN. */
static void put_quoted(struct ut_test *t, const char *s)
{
    if (!s) {
        puts_(t, "NULL");
        return;
    }
    puts_(t, "\"");
    size_t i = 0;
    for (; s[i] && i < 64; ++i) {
        unsigned char c = (unsigned char)s[i];
        if (c >= 32 && c < 127 && c != '"' && c != '\\') {
            put(t, s + i, 1);
        } else {
            const char *hex = "0123456789abcdef";
            char text[4] = {'\\', 'x', hex[c >> 4], hex[c & 15]};
            put(t, text, 4);
        }
    }
    puts_(t, s[i] ? "\"..." : "\"");
}

/* "# check failed: EXPRESSION at FILE:LINE" */
static void failure(struct ut_test *t, const char *expression, const char *file, unsigned line)
{
    ++t->failures;
    puts_(t, "# check failed: ");
    puts_(t, expression);
    puts_(t, " at ");
    puts_(t, file);
    puts_(t, ":");
    put_uint(t, line);
    puts_(t, "\n");
}

bool ut_check(struct ut_test *t, bool ok, const char *expression, const char *file, unsigned line)
{
    ++t->checks;
    if (!ok) { failure(t, expression, file, line); }
    return ok;
}

bool ut_check_uint(
    struct ut_test *t, uint64_t got, uint64_t want, const char *expression, const char *file, unsigned line)
{
    if (ut_check(t, got == want, expression, file, line)) { return true; }
    puts_(t, "#   got ");
    put_uint(t, got);
    puts_(t, ", want ");
    put_uint(t, want);
    puts_(t, "\n");
    return false;
}

bool ut_check_int(struct ut_test *t, int64_t got, int64_t want, const char *expression, const char *file, unsigned line)
{
    if (ut_check(t, got == want, expression, file, line)) { return true; }
    puts_(t, "#   got ");
    put_int(t, got);
    puts_(t, ", want ");
    put_int(t, want);
    puts_(t, "\n");
    return false;
}

static bool equal_strings(const char *a, const char *b)
{
    if (!a || !b) { return a == b; }
    while (*a && *a == *b) {
        ++a;
        ++b;
    }
    return *a == *b;
}

bool ut_check_str(
    struct ut_test *t, const char *got, const char *want, const char *expression, const char *file, unsigned line)
{
    if (ut_check(t, equal_strings(got, want), expression, file, line)) { return true; }
    puts_(t, "#   got ");
    put_quoted(t, got);
    puts_(t, ", want ");
    put_quoted(t, want);
    puts_(t, "\n");
    return false;
}

bool ut_check_mem(
    struct ut_test *t, const void *got, const void *want, size_t bytes, const char *expression, const char *file,
    unsigned line)
{
    const unsigned char *a = got, *b = want;
    size_t i = 0;
    while (i < bytes && a[i] == b[i]) { ++i; }
    if (ut_check(t, i == bytes, expression, file, line)) { return true; }
    puts_(t, "#   byte ");
    put_uint(t, i);
    puts_(t, " of ");
    put_uint(t, bytes);
    puts_(t, ": got ");
    put_hex(t, a[i]);
    puts_(t, ", want ");
    put_hex(t, b[i]);
    puts_(t, "\n");
    return false;
}

void ut_skip(struct ut_test *t, const char *reason) { t->skip = reason ? reason : ""; }

void ut_note(struct ut_test *t, const char *text)
{
    puts_(t, "# ");
    puts_(t, text);
    puts_(t, "\n");
}

/* "suite.case" into name; false when it does not fit. */
static bool full_name(const struct ut_suite *suite, const struct ut_case *c, char *name, size_t capacity)
{
    size_t a = length(suite->name), b = length(c->name);
    if (a + 1 + b >= capacity) { return false; }
    for (size_t i = 0; i < a; ++i) { name[i] = suite->name[i]; }
    name[a] = '.';
    for (size_t i = 0; i <= b; ++i) { name[a + 1 + i] = c->name[i]; }
    return true;
}

static bool contains(const char *text, const char *part)
{
    if (!part || !*part) { return true; }
    for (; *text; ++text) {
        size_t i = 0;
        while (part[i] && text[i] == part[i]) { ++i; }
        if (!part[i]) { return true; }
    }
    return false;
}

static bool selected(const struct ut_suite *suite, const struct ut_case *c, const char *filter, char *name)
{ return full_name(suite, c, name, 160) && contains(name, filter); }

bool ut_list(const struct ut_suite *suites, size_t count, const char *filter, ut_write write, void *context)
{
    struct ut_test t = {.write = write, .context = context};
    char name[160];
    for (size_t s = 0; s < count; ++s) {
        for (size_t c = 0; c < suites[s].count; ++c) {
            if (!selected(&suites[s], &suites[s].cases[c], filter, name)) { continue; }
            puts_(&t, name);
            puts_(&t, "\n");
        }
    }
    return !t.output_failed;
}

static _Alignas(16) unsigned char fixture[UT_FIXTURE_BYTES];

bool ut_run(
    const struct ut_suite *suites, size_t count, const char *filter, ut_write write, void *context,
    struct ut_summary *summary)
{
    struct ut_test out = {.write = write, .context = context};
    char name[160];
    unsigned planned = 0, number = 0;
    *summary = (struct ut_summary){0};
    for (size_t s = 0; s < count; ++s) {
        for (size_t c = 0; c < suites[s].count; ++c) {
            planned += selected(&suites[s], &suites[s].cases[c], filter, name);
        }
    }
    puts_(&out, "TAP version 13\n1..");
    put_uint(&out, planned);
    puts_(&out, "\n");
    for (size_t s = 0; s < count; ++s) {
        const struct ut_suite *suite = &suites[s];
        for (size_t c = 0; c < suite->count; ++c) {
            if (!selected(suite, &suite->cases[c], filter, name)) { continue; }
            struct ut_test t = {.write = write, .context = context, .output_failed = out.output_failed};
            if (suite->fixture_bytes > UT_FIXTURE_BYTES) {
                ++t.failures;
                ut_note(&t, "fixture larger than UT_FIXTURE_BYTES");
            } else {
                for (size_t i = 0; i < suite->fixture_bytes; ++i) { fixture[i] = 0; }
                if (suite->setup && !suite->setup(fixture)) {
                    ++t.failures;
                    ut_note(&t, "setup failed");
                } else {
                    suite->cases[c].run(&t, fixture);
                    if (suite->teardown) { suite->teardown(fixture); }
                }
            }
            ++summary->tests;
            puts_(&t, t.failures ? "not ok " : "ok ");
            put_uint(&t, ++number);
            puts_(&t, " - ");
            puts_(&t, name);
            if (t.failures) {
                ++summary->failed;
            } else if (t.skip) {
                ++summary->skipped;
                puts_(&t, " # SKIP");
                if (*t.skip) {
                    puts_(&t, " ");
                    puts_(&t, t.skip);
                }
            } else {
                ++summary->passed;
            }
            puts_(&t, "\n");
            out.output_failed = t.output_failed;
        }
    }
    return !out.output_failed;
}

void ut_tap_begin(struct ut_tap *tap) { *tap = (struct ut_tap){0}; }

static char lower(char c) { return c >= 'A' && c <= 'Z' ? (char)(c + 32) : c; }

static bool starts(const char *s, size_t n, const char *prefix, bool fold)
{
    size_t i = 0;
    for (; prefix[i]; ++i) {
        if (i >= n || (fold ? lower(s[i]) : s[i]) != prefix[i]) { return false; }
    }
    return true;
}

/* Reads decimal digits at s[*i]; false when there are none or too many. */
static bool number(const char *s, size_t n, size_t *i, unsigned *value)
{
    size_t start = *i;
    uint64_t v = 0;
    while (*i < n && s[*i] >= '0' && s[*i] <= '9' && *i - start < 9) { v = v * 10 + (unsigned)(s[(*i)++] - '0'); }
    *value = (unsigned)v;
    return *i > start && !(*i < n && s[*i] >= '0' && s[*i] <= '9');
}

static void tap_line(struct ut_tap *tap, const char *s, size_t n)
{
    while (n && s[n - 1] == '\r') { --n; }
    size_t i = 0;
    if (starts(s, n, "1..", false)) {
        i = 3;
        unsigned planned;
        if (tap->plan_seen || !number(s, n, &i, &planned)) {
            tap->plan_error = true;
            return;
        }
        tap->planned = planned;
        tap->plan_seen = true;
        return;
    }
    if (starts(s, n, "Bail out!", false)) {
        tap->bail = true;
        return;
    }
    bool ok = starts(s, n, "ok", false);
    if (!ok && !starts(s, n, "not ok", false)) { return; }
    i = ok ? 2 : 6;
    if (i < n && s[i] != ' ' && s[i] != '\t') { return; }
    while (i < n && (s[i] == ' ' || s[i] == '\t')) { ++i; }
    unsigned value;
    size_t at = i;
    if (i < n && s[i] >= '0' && s[i] <= '9') {
        if (!number(s, n, &at, &value) || value != tap->tests + 1) { tap->numbering_error = true; }
    }
    ++tap->tests;
    /* The directive follows the first '#' that no backslash escapes. */
    enum { NONE, SKIP, TODO } directive = NONE;
    for (size_t k = at; k < n; ++k) {
        if (s[k] == '\\') {
            ++k;
        } else if (s[k] == '#') {
            ++k;
            while (k < n && (s[k] == ' ' || s[k] == '\t')) { ++k; }
            directive = starts(s + k, n - k, "skip", true) ? SKIP : starts(s + k, n - k, "todo", true) ? TODO : NONE;
            break;
        }
    }
    if (directive == TODO) {
        ++tap->todo;
    } else if (directive == SKIP) {
        ++tap->skipped;
    } else if (ok) {
        ++tap->passed;
    } else {
        ++tap->failed;
    }
}

void ut_tap_feed(struct ut_tap *tap, const char *data, size_t bytes)
{
    for (size_t i = 0; i < bytes; ++i) {
        if (data[i] == '\n') {
            tap_line(tap, tap->line, tap->used);
            tap->used = 0;
        } else if (tap->used < UT_TAP_LINE_BYTES) {
            tap->line[tap->used++] = data[i];
        }
    }
}

bool ut_tap_end(struct ut_tap *tap)
{
    if (tap->used) {
        tap_line(tap, tap->line, tap->used);
        tap->used = 0;
    }
    return tap->plan_seen && !tap->plan_error && tap->tests == tap->planned && !tap->failed && !tap->bail &&
        !tap->numbering_error;
}
