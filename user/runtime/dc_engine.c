/* dc interpreter (task 670); see dc_engine.h. */
#include "dc_engine.h"

static size_t length_of(const char *s)
{
    size_t n = 0;
    while (s[n]) { ++n; }
    return n;
}

void dc_init(struct dc *d, dc_write out, dc_write errors, void *context)
{
    d->depth = 0;
    d->input_radix = d->output_radix = 10;
    d->quit = d->in_number = d->in_comment = d->negative = false;
    d->digit_count = 0;
    d->pending_command = 0;
    d->out = out;
    d->errors = errors;
    d->context = context;
    for (int i = 0; i < 26; ++i) { d->register_set[i] = false; }
}

static bool complain(struct dc *d, const char *message)
{
    if (d->errors) {
        (void)d->errors(d->context, "dc: ", 4);
        (void)d->errors(d->context, message, length_of(message));
        (void)d->errors(d->context, "\n", 1);
    }
    return true;
}

static bool push(struct dc *d, const struct bn *n)
{
    if (d->depth == DC_STACK) { return complain(d, "stack full"); }
    d->stack[d->depth++] = *n;
    return true;
}

/* Prints n in the output radix, wrapped at 70 columns as GNU dc does. */
static bool print_number(struct dc *d, const struct bn *n, bool newline)
{
    static char text[1700];
    size_t bytes = bn_format(n, d->output_radix, text, sizeof(text));
    if (!bytes) { return complain(d, "number too long to print"); }
    for (size_t at = 0; at < bytes;) {
        size_t chunk = bytes - at > DC_LINE - 1 ? DC_LINE - 1 : bytes - at;
        if (!d->out(d->context, text + at, chunk)) { return false; }
        at += chunk;
        if (at < bytes && !d->out(d->context, "\\\n", 2)) { return false; }
    }
    return !newline || d->out(d->context, "\n", 1);
}

static bool finish_number(struct dc *d)
{
    if (!d->in_number) { return true; }
    d->in_number = false;
    struct bn n;
    if (!bn_parse(&n, d->digits, d->digit_count, d->input_radix)) {
        d->digit_count = 0;
        return complain(d, "bad number");
    }
    n.negative = d->negative && !bn_is_zero(&n);
    d->digit_count = 0;
    d->negative = false;
    return push(d, &n);
}

static bool binary(struct dc *d, char op)
{
    if (d->depth < 2 || (op == '|' && d->depth < 3)) { return complain(d, "stack empty"); }
    static struct bn r, s;
    struct bn *b = &d->stack[d->depth - 1], *a = &d->stack[d->depth - 2];
    bool ok = true;
    switch (op) {
        case '+': ok = bn_add(&r, a, b); break;
        case '-': ok = bn_sub(&r, a, b); break;
        case '*': ok = bn_mul(&r, a, b); break;
        case '/':
        case '%':
        case '~':
            if (bn_is_zero(b)) { return complain(d, "divide by zero"); }
            ok = bn_divmod(&r, &s, a, b);
            if (op == '%') { r = s; }
            break;
        case '^':
            if (b->negative) { return complain(d, "negative exponent"); }
            ok = bn_pow(&r, a, b);
            break;
        case '|': {
            struct bn *base = &d->stack[d->depth - 3];
            if (a->negative) { return complain(d, "negative exponent"); }
            if (bn_is_zero(b)) { return complain(d, "remainder by zero"); }
            ok = bn_powmod(&r, base, a, b);
            if (ok) {
                d->depth -= 3;
                return push(d, &r);
            }
            break;
        }
        default: break;
    }
    if (!ok) { return complain(d, "number too large"); }
    d->depth -= 2;
    if (!push(d, &r)) { return false; }
    return op != '~' || push(d, &s);
}

static bool command(struct dc *d, char c)
{
    struct bn n;
    if (d->pending_command) {
        char which = d->pending_command;
        d->pending_command = 0;
        if (c < 'a' || c > 'z') { return complain(d, "registers are a-z"); }
        unsigned reg = (unsigned)(c - 'a');
        if (which == 's') {
            if (!d->depth) { return complain(d, "stack empty"); }
            d->registers[reg] = d->stack[--d->depth];
            d->register_set[reg] = true;
            return true;
        }
        if (!d->register_set[reg]) { bn_set_u64(&d->registers[reg], 0); }
        return push(d, &d->registers[reg]);
    }
    switch (c) {
        case '+':
        case '-':
        case '*':
        case '/':
        case '%':
        case '~':
        case '^':
        case '|': return binary(d, c);
        case 'v':
            if (!d->depth) { return complain(d, "stack empty"); }
            if (d->stack[d->depth - 1].negative) { return complain(d, "square root of negative number"); }
            (void)bn_sqrt(&n, &d->stack[d->depth - 1]);
            d->stack[d->depth - 1] = n;
            return true;
        case 'p':
        case 'n':
            if (!d->depth) { return complain(d, "stack empty"); }
            if (!print_number(d, &d->stack[d->depth - 1], c == 'p')) { return false; }
            if (c == 'n') { --d->depth; }
            return true;
        case 'f':
            for (unsigned i = d->depth; i-- > 0;) {
                if (!print_number(d, &d->stack[i], true)) { return false; }
            }
            return true;
        case 'c': d->depth = 0; return true;
        case 'd':
            if (!d->depth) { return complain(d, "stack empty"); }
            return push(d, &d->stack[d->depth - 1]);
        case 'r':
            if (d->depth < 2) { return complain(d, "stack empty"); }
            n = d->stack[d->depth - 1];
            d->stack[d->depth - 1] = d->stack[d->depth - 2];
            d->stack[d->depth - 2] = n;
            return true;
        case 'z': bn_set_u64(&n, d->depth); return push(d, &n);
        case 's':
        case 'l': d->pending_command = c; return true;
        case 'i':
        case 'o':
        case 'k': {
            if (!d->depth) { return complain(d, "stack empty"); }
            struct bn *top = &d->stack[d->depth - 1];
            uint64_t v = top->used == 1 && !top->negative ? top->limb[0] : top->used ? 999 : 0;
            --d->depth;
            if (c == 'k') { return v ? complain(d, "fractions are not supported; scale stays 0") : true; }
            if (v < 2 || v > 16) {
                return complain(d, c == 'i' ? "input base must be 2 to 16" : "output base must be 2 to 16");
            }
            if (c == 'i') {
                d->input_radix = (unsigned)v;
            } else {
                d->output_radix = (unsigned)v;
            }
            return true;
        }
        case 'I':
        case 'O':
        case 'K': bn_set_u64(&n, c == 'I' ? d->input_radix : c == 'O' ? d->output_radix : 0); return push(d, &n);
        case 'q': d->quit = true; return true;
        case '#': d->in_comment = true; return true;
        case '.': return complain(d, "fractions are not supported");
        case '[':
        case ']':
        case 'x': return complain(d, "strings and macros are not supported");
        default: return complain(d, "unimplemented command");
    }
}

bool dc_run(struct dc *d, const char *text, size_t bytes)
{
    for (size_t i = 0; i < bytes && !d->quit; ++i) {
        char c = text[i];
        if (d->in_comment) {
            d->in_comment = c != '\n';
            continue;
        }
        bool digit = (c >= '0' && c <= '9') || (c >= 'A' && c <= 'F');
        if (digit && !d->pending_command) {
            if (d->digit_count + 1 < sizeof(d->digits)) { d->digits[d->digit_count++] = c; }
            d->in_number = true;
            continue;
        }
        if (!finish_number(d)) { return false; }
        if (c == '_' && !d->pending_command) {
            d->negative = true;
            continue;
        }
        if (c == ' ' || c == '\t' || c == '\n' || c == '\r') { continue; }
        if (!command(d, c)) { return false; }
    }
    return true;
}

bool dc_end(struct dc *d) { return finish_number(d); }
