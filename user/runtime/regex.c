#include "regex.h"
#include "libc.h"

enum { STATES = 192 };
enum op { NEXT, SPLIT, BYTE, ANY, SET, BOL, EOL, MATCH };
struct state {
    unsigned short next, other;
    unsigned char op, ch, bits[32];
    bool negative;
};
struct program {
    unsigned count, start, flags;
    struct state code[STATES];
};
struct parser {
    struct program *program;
    const unsigned char *text;
    unsigned depth, groups;
    int error;
};
struct fragment {
    unsigned first, last;
};

static unsigned emit(struct parser *p, enum op op)
{
    if (p->error || p->program->count == STATES) {
        p->error = REG_ESPACE;
        return 0;
    }
    unsigned id = p->program->count++;
    p->program->code[id].op = (unsigned char)op;
    return id;
}
static struct fragment transition(struct parser *p, enum op op)
{
    unsigned first = emit(p, op), last = emit(p, NEXT);
    p->program->code[first].next = (unsigned short)last;
    return (struct fragment){first, last};
}
static void bit(struct state *row, unsigned ch) { row->bits[ch / 8] |= 1u << (ch % 8); }

static struct fragment expression(struct parser *);
static bool extended(const struct parser *p) { return (p->program->flags & REG_EXTENDED) != 0; }
static struct fragment atom(struct parser *p)
{
    unsigned ch = *p->text++;
    if (ch == '(' && extended(p)) {
        if (++p->depth > 24) {
            p->error = REG_BADPAT;
            return (struct fragment){0};
        }
        ++p->groups;
        struct fragment inner = expression(p);
        if (*p->text != ')') {
            p->error = REG_BADPAT;
        } else {
            ++p->text;
        }
        --p->depth;
        return inner;
    }
    if (ch == '[') {
        struct fragment f = transition(p, SET);
        struct state *row = &p->program->code[f.first];
        row->negative = *p->text == '^';
        if (row->negative) { ++p->text; }
        bool first = true;
        while (*p->text && (*p->text != ']' || first)) {
            unsigned low = *p->text++, high = low;
            first = false;
            if (*p->text == '-' && p->text[1] && p->text[1] != ']') {
                high = p->text[1];
                p->text += 2;
            }
            if (high < low) {
                p->error = REG_BADPAT;
                return f;
            }
            for (unsigned value = low; value <= high; ++value) {
                bit(row, value);
                if (p->program->flags & REG_ICASE) {
                    bit(row, (unsigned)tolower((int)value));
                    bit(row, (unsigned)toupper((int)value));
                }
            }
        }
        if (*p->text != ']') {
            p->error = REG_BADPAT;
        } else {
            ++p->text;
        }
        return f;
    }
    if (ch == '.' || ch == '^' || ch == '$') { return transition(p, ch == '.' ? ANY : ch == '^' ? BOL : EOL); }
    if (ch == '\\') {
        if (!*p->text) {
            p->error = REG_BADPAT;
            return (struct fragment){0};
        }
        ch = *p->text++;
    } else if (ch == '*' || (extended(p) && (ch == '?' || ch == '+'))) {
        p->error = REG_BADPAT;
        return (struct fragment){0};
    }
    struct fragment f = transition(p, BYTE);
    p->program->code[f.first].ch = (unsigned char)(p->program->flags & REG_ICASE ? tolower((int)ch) : (int)ch);
    return f;
}
static bool closes(const struct parser *p)
{ return !*p->text || (extended(p) && (*p->text == '|' || *p->text == ')')); }
static struct fragment sequence(struct parser *p)
{
    struct fragment sequence = transition(p, NEXT);
    while (!p->error && !closes(p)) {
        struct fragment a = atom(p);
        unsigned quantifier = *p->text;
        if (quantifier == '*' || (extended(p) && (quantifier == '?' || quantifier == '+'))) {
            ++p->text;
            unsigned gate = emit(p, SPLIT), end = emit(p, NEXT);
            p->program->code[gate].next = (unsigned short)a.first;
            p->program->code[gate].other = (unsigned short)end;
            p->program->code[a.last].next = (unsigned short)(quantifier == '?' ? end : gate);
            a = (struct fragment){quantifier == '+' ? a.first : gate, end};
        }
        p->program->code[sequence.last].next = (unsigned short)a.first;
        sequence.last = a.last;
    }
    return sequence;
}
static struct fragment expression(struct parser *p)
{
    struct fragment left = sequence(p);
    while (!p->error && extended(p) && *p->text == '|') {
        ++p->text;
        struct fragment right = sequence(p);
        unsigned first = emit(p, SPLIT), last = emit(p, NEXT);
        p->program->code[first].next = (unsigned short)left.first;
        p->program->code[first].other = (unsigned short)right.first;
        p->program->code[left.last].next = p->program->code[right.last].next = (unsigned short)last;
        left = (struct fragment){first, last};
    }
    return left;
}
int regcomp(regex_t *regex, const char *pattern, int flags)
{
    if (!regex || !pattern || flags & ~(REG_EXTENDED | REG_ICASE | REG_NOSUB | REG_NEWLINE)) { return REG_BADPAT; }
    *regex = (regex_t){0};
    struct program *program = calloc(1, sizeof(*program));
    if (!program) { return REG_ESPACE; }
    program->flags = (unsigned)flags;
    struct parser p = {.program = program, .text = (const unsigned char *)pattern};
    struct fragment f = expression(&p);
    if (*p.text && !p.error) { p.error = REG_BADPAT; }
    if (!p.error) {
        program->code[f.last].op = MATCH;
        program->start = f.first;
    }
    if (p.error) {
        free(program);
        return p.error;
    }
    *regex = (regex_t){p.groups, program};
    return 0;
}

struct state_set {
    bool seen[STATES];
    unsigned short work[STATES];
    unsigned count;
};
static void enqueue(struct state_set *set, unsigned id)
{
    if (!set->seen[id]) {
        set->seen[id] = true;
        set->work[set->count++] = (unsigned short)id;
    }
}
static bool closure(const struct program *p, struct state_set *set, bool bol, bool eol)
{
    bool match = false;
    for (unsigned i = 0; i < set->count; ++i) {
        const struct state *row = &p->code[set->work[i]];
        switch (row->op) {
            case SPLIT:
                enqueue(set, row->other);
                enqueue(set, row->next);
                break;
            case NEXT: enqueue(set, row->next); break;
            case BOL:
                if (bol) { enqueue(set, row->next); }
                break;
            case EOL:
                if (eol) { enqueue(set, row->next); }
                break;
            case MATCH: match = true; break;
            default: break;
        }
    }
    return match;
}
int regexec(const regex_t *regex, const char *text, size_t count, regmatch_t matches[], int flags)
{
    if (!regex || !regex->program || !text) { return REG_BADPAT; }
    const struct program *p = regex->program;
    bool lines = (p->flags & REG_NEWLINE) != 0;
    for (size_t start = 0;; ++start) {
        struct state_set sets[2] = {0};
        unsigned lane = 0;
        enqueue(&sets[0], p->start);
        size_t end = SIZE_MAX;
        for (size_t at = start; sets[lane].count; ++at) {
            struct state_set *active = &sets[lane], *next = &sets[1 - lane];
            unsigned ch = (unsigned char)text[at];
            bool bol = (!at && !(flags & REG_NOTBOL)) || (lines && at && text[at - 1] == '\n');
            bool eol = (!ch && !(flags & REG_NOTEOL)) || (lines && ch == '\n');
            if (closure(p, active, bol, eol)) { end = at; }
            if (!ch) { break; }
            *next = (struct state_set){0};
            for (unsigned i = 0; i < active->count; ++i) {
                const struct state *row = &p->code[active->work[i]];
                bool match = false;
                if (row->op == BYTE) {
                    match = row->ch == (p->flags & REG_ICASE ? (unsigned)tolower((int)ch) : ch);
                } else if (row->op == ANY) {
                    match = !lines || ch != '\n';
                } else if (row->op == SET) {
                    match = ((row->bits[ch / 8] >> (ch % 8) & 1) != 0) != row->negative;
                    if (row->negative && lines && ch == '\n') { match = false; }
                }
                if (match) { enqueue(next, row->next); }
            }
            lane = 1 - lane;
        }
        if (end != SIZE_MAX) {
            if (!(p->flags & REG_NOSUB) && count && matches) {
                matches[0] = (regmatch_t){(regoff_t)start, (regoff_t)end};
                for (size_t i = 1; i < count; ++i) { matches[i] = (regmatch_t){-1, -1}; }
            }
            return 0;
        }
        if (!text[start]) { break; }
    }
    return REG_NOMATCH;
}
size_t regerror(int status, const regex_t *regex, char *out, size_t capacity)
{
    (void)regex;
    const char *msg = status == 0 ? "success"
        : status == REG_NOMATCH   ? "no match"
        : status == REG_ESPACE    ? "regular expression exhausted space"
                                  : "invalid regular expression";
    size_t needed = strlen(msg) + 1;
    if (capacity && out) {
        size_t n = needed < capacity ? needed : capacity;
        memcpy(out, msg, n - 1);
        out[n - 1] = 0;
    }
    return needed;
}
void regfree(regex_t *regex)
{
    if (regex) {
        free(regex->program);
        *regex = (regex_t){0};
    }
}
