/* uloc engine (task 688); see sloc.h. Self-contained. */
#include "sloc.h"

enum { S_NORMAL, S_LINE, S_BLOCK, S_STRING, S_HEREDOC, S_HERESTRING };
enum { CARRY = 4 };

static bool space(char c) { return c == ' ' || c == '\t' || c == '\r' || c == '\f' || c == '\v'; }
static bool word(char c)
{ return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_'; }
static char lower(char c) { return c >= 'A' && c <= 'Z' ? (char)(c + 32) : c; }

static bool ends_with(const char *name, size_t bytes, const char *suffix)
{
    size_t n = 0;
    while (suffix[n]) { ++n; }
    if (n >= bytes) { return false; }
    for (size_t i = 0; i < n; ++i) {
        if (lower(name[bytes - n + i]) != suffix[i]) { return false; }
    }
    return true;
}

enum sl_language sl_language(const char *name)
{
    static const struct {
        const char *suffix;
        enum sl_language language;
    } table[] = {
        {".c", SL_C},
        {".h", SL_C},
        {".s", SL_ASSEMBLY},
        {".asm", SL_ASSEMBLY},
        {".py", SL_PYTHON},
        {".ps1", SL_POWERSHELL},
        {".psm1", SL_POWERSHELL},
        {".psd1", SL_POWERSHELL},
        {".sh", SL_SHELL},
        {".bash", SL_SHELL},
        {".md", SL_MARKDOWN},
        {".markdown", SL_MARKDOWN}};
    size_t bytes = 0;
    while (name[bytes]) { ++bytes; }
    for (size_t i = 0; i < sizeof(table) / sizeof(table[0]); ++i) {
        if (ends_with(name, bytes, table[i].suffix)) { return table[i].language; }
    }
    return SL_LANGUAGES;
}

const char *sl_name(enum sl_language language)
{
    static const char *const names[] = {"C", "Assembly", "Python", "PowerShell", "Shell", "Markdown"};
    return language < SL_LANGUAGES ? names[language] : "other";
}

void sl_begin(struct sl_file *f, enum sl_language language)
{ *f = (struct sl_file){.language = language, .before = '\n'}; }

/* Marks a character of the current line as code or comment. */
static void text(struct sl_file *f, char c, bool comment)
{
    if (space(c)) { return; }
    if (comment) {
        f->comment = true;
    } else {
        f->code = true;
    }
}

static bool at(const char *s, size_t i, size_t n, const char *sequence)
{
    for (size_t k = 0; sequence[k]; ++k) {
        if (i + k >= n || s[i + k] != sequence[k]) { return false; }
    }
    return true;
}

/* The length of a Python string prefix (r, b, f, u, rb, br, fr, rf) before
 * a quote at s[i], or -1. */
static int python_prefix(const char *s, size_t i, size_t n, char before)
{
    if (word(before)) { return -1; }
    for (int k = 0; k < 3 && i + (size_t)k < n; ++k) {
        char c = s[i + (size_t)k];
        if (c == '\'' || c == '"') { return k; }
        c = lower(c);
        if (c != 'r' && c != 'b' && c != 'f' && c != 'u') { return -1; }
    }
    return -1;
}

static void start_string(struct sl_file *f, char quote, bool triple, bool docstring)
{
    f->state = S_STRING;
    f->quote = quote;
    f->triple = triple;
    f->docstring = docstring;
}

/* One character inside a string; returns the characters consumed. */
static size_t string_char(struct sl_file *f, const char *s, size_t i, size_t n)
{
    char c = s[i], q = f->quote;
    bool shell_single = f->language == SL_SHELL && q == '\'';
    text(f, c, f->docstring);
    if (f->language == SL_POWERSHELL) {
        if (c == '`' && q == '"') {
            f->escape_end = i + 1 >= n;
            return i + 1 < n ? 2 : 1;
        }
        if (c == q) {
            if (i + 1 < n && s[i + 1] == q) { return 2; }
            f->state = S_NORMAL;
        }
        return 1;
    }
    if (c == '\\' && !shell_single) {
        f->escape_end = i + 1 >= n;
        if (i + 1 < n) { text(f, s[i + 1], f->docstring); }
        return i + 1 < n ? 2 : 1;
    }
    if (c == q) {
        if (!f->triple) {
            f->state = S_NORMAL;
            return 1;
        }
        if (i + 2 < n && s[i + 1] == q && s[i + 2] == q) {
            f->state = S_NORMAL;
            return 3;
        }
    }
    return 1;
}

/* Reads a here-document word after "<<" at s[i]; returns the characters
 * consumed. */
static size_t heredoc(struct sl_file *f, const char *s, size_t i, size_t n)
{
    size_t j = i + 2;
    bool strip = j < n && s[j] == '-';
    j += strip;
    while (j < n && space(s[j])) { ++j; }
    char quote = j < n && (s[j] == '\'' || s[j] == '"' || s[j] == '\\') ? s[j] : 0;
    j += quote != 0;
    unsigned bytes = 0;
    while (j < n && word(s[j]) && bytes < SL_DELIMITER_BYTES) { f->pending[bytes++] = s[j++]; }
    if (quote && quote != '\\' && j < n && s[j] == quote) { ++j; }
    if (bytes && bytes < SL_DELIMITER_BYTES) {
        f->pending_bytes = bytes;
        f->heredoc_next = true;
        f->strip_tabs = strip;
    }
    return j - i;
}

static size_t normal_char(struct sl_file *f, const char *s, size_t i, size_t n)
{
    char c = s[i], before = i ? s[i - 1] : f->before;
    bool fresh = !f->code && !f->comment;
    switch (f->language) {
        case SL_C:
        case SL_ASSEMBLY:
            if (at(s, i, n, "/*")) {
                f->state = S_BLOCK;
                f->close = '*';
                f->comment = true;
                return 2;
            }
            if (at(s, i, n, "//") ||
                (f->language == SL_ASSEMBLY && c == '#' && fresh &&
                 (i + 1 >= n || space(s[i + 1]) || s[i + 1] == '#'))) {
                f->state = S_LINE;
                f->comment = true;
                return 1;
            }
            if (c == '"' || c == '\'') {
                f->code = true;
                start_string(f, c, false, false);
                return 1;
            }
            break;
        case SL_PYTHON: {
            if (c == '#') {
                f->state = S_LINE;
                f->comment = true;
                return 1;
            }
            int prefix = python_prefix(s, i, n, before);
            if (prefix >= 0) {
                size_t q = i + (size_t)prefix;
                char quote = s[q];
                bool triple = q + 2 < n && s[q + 1] == quote && s[q + 2] == quote;
                bool docstring = triple && fresh && !f->depth && !f->continued;
                text(f, c, docstring);
                start_string(f, quote, triple, docstring);
                return (size_t)prefix + (triple ? 3 : 1);
            }
            if (c == '(' || c == '[' || c == '{') { ++f->depth; }
            if ((c == ')' || c == ']' || c == '}') && f->depth) { --f->depth; }
            if (c == '\\') { f->escape_end = i + 1 >= n; }
            break;
        }
        case SL_POWERSHELL:
            if (at(s, i, n, "<#")) {
                f->state = S_BLOCK;
                f->close = '#';
                f->comment = true;
                return 2;
            }
            if (c == '#' &&
                (space(before) || before == ';' || before == '{' || before == '}' || before == '(' || before == ')' ||
                 before == '|' || before == '&' || before == ',' || before == '=' || before == '\n')) {
                f->state = S_LINE;
                f->comment = true;
                return 1;
            }
            if (c == '@' && i + 1 < n && (s[i + 1] == '\'' || s[i + 1] == '"')) {
                size_t j = i + 2;
                while (j < n && space(s[j])) { ++j; }
                if (j == n) {
                    f->code = true;
                    f->herestring_next = s[i + 1];
                    return n - i;
                }
            }
            if (c == '\'' || c == '"') {
                f->code = true;
                start_string(f, c, false, false);
                return 1;
            }
            break;
        case SL_SHELL:
            if (c == '#' &&
                (space(before) || before == ';' || before == '|' || before == '&' || before == '(' || before == ')' ||
                 before == '\n')) {
                f->state = S_LINE;
                f->comment = true;
                return 1;
            }
            if (c == '\\') {
                f->code = true;
                return i + 1 < n ? 2 : 1;
            }
            if (c == '\'' || c == '"') {
                f->code = true;
                start_string(f, c, false, false);
                return 1;
            }
            if (at(s, i, n, "<<") && !at(s, i, n, "<<<")) {
                f->code = true;
                return heredoc(f, s, i, n);
            }
            break;
        case SL_MARKDOWN:
            if (at(s, i, n, "<!--")) {
                f->state = S_BLOCK;
                f->close = '-';
                f->comment = true;
                return 4;
            }
            break;
        default: break;
    }
    text(f, c, false);
    return 1;
}

static bool line_is(const struct sl_file *f, const char *s, size_t n, const char *word_, unsigned bytes)
{
    size_t i = 0;
    while (f->strip_tabs && i < n && s[i] == '\t') { ++i; }
    while (n > i && s[n - 1] == '\r') { --n; }
    if (n - i != bytes) { return false; }
    for (unsigned k = 0; k < bytes; ++k) {
        if (s[i + k] != word_[k]) { return false; }
    }
    return true;
}

/* Handles s[0..limit) of the current line, looking ahead to n; returns
 * where it stopped, at or past limit. */
static size_t process(struct sl_file *f, const char *s, size_t limit, size_t n, bool start, bool end)
{
    size_t i = 0;
    if (f->state == S_HEREDOC) {
        if (start && end && line_is(f, s, n, f->delimiter, f->delimiter_bytes)) {
            f->code = true;
            f->state = S_NORMAL;
            return n;
        }
        for (; i < limit; ++i) { text(f, s[i], false); }
        return i;
    }
    if (f->state == S_HERESTRING) {
        if (start && n >= 2 && s[0] == f->quote && s[1] == '@') {
            f->code = true;
            f->state = S_NORMAL;
            i = 2;
        } else {
            for (; i < limit; ++i) { text(f, s[i], false); }
            return i;
        }
    }
    while (i < limit) {
        switch (f->state) {
            case S_LINE: text(f, s[i++], true); break;
            case S_BLOCK: {
                const char *close = f->close == '*' ? "*/" : f->close == '#' ? "#>" : "-->";
                if (at(s, i, n, close)) {
                    f->comment = true;
                    f->state = S_NORMAL;
                    i += f->close == '-' ? 3 : 2;
                } else {
                    text(f, s[i++], true);
                }
                break;
            }
            case S_STRING: i += string_char(f, s, i, n); break;
            default: i += normal_char(f, s, i, n); break;
        }
    }
    if (i) { f->before = s[i - 1 < n ? i - 1 : n - 1]; }
    return i;
}

static void end_line(struct sl_file *f)
{
    if (f->code) {
        ++f->counts.code;
    } else if (f->comment) {
        ++f->counts.comment;
    } else {
        ++f->counts.blank;
    }
    bool escaped = f->escape_end;
    f->code = f->comment = f->escape_end = f->partial = false;
    f->before = '\n';
    if (f->state == S_LINE) { f->state = S_NORMAL; }
    /* C and one-line Python strings end at the line unless a backslash
     * continues them. */
    if (f->state == S_STRING && !escaped && !f->triple &&
        (f->language == SL_C || f->language == SL_ASSEMBLY || f->language == SL_PYTHON)) {
        f->state = S_NORMAL;
    }
    f->continued = f->language == SL_PYTHON && f->state == S_NORMAL && escaped;
    if (f->heredoc_next && f->state == S_NORMAL) {
        for (unsigned k = 0; k < f->pending_bytes; ++k) { f->delimiter[k] = f->pending[k]; }
        f->delimiter_bytes = f->pending_bytes;
        f->state = S_HEREDOC;
    }
    if (f->herestring_next && f->state == S_NORMAL) {
        f->quote = f->herestring_next;
        f->state = S_HERESTRING;
    }
    f->heredoc_next = false;
    f->herestring_next = 0;
}

void sl_feed(struct sl_file *f, const char *data, size_t bytes)
{
    for (size_t i = 0; i < bytes; ++i) {
        if (data[i] == '\n') {
            (void)process(f, f->line, f->used, f->used, !f->partial, true);
            f->used = 0;
            end_line(f);
            continue;
        }
        f->line[f->used++] = data[i];
        if (f->used == SL_LINE_BYTES) {
            /* A long line goes in pieces; the last bytes wait for the next
             * piece so that no comment or quote sequence is split. */
            size_t stop = process(f, f->line, SL_LINE_BYTES - CARRY, SL_LINE_BYTES, !f->partial, false);
            f->partial = true;
            size_t keep = stop < SL_LINE_BYTES ? SL_LINE_BYTES - stop : 0;
            for (size_t k = 0; k < keep; ++k) { f->line[k] = f->line[stop + k]; }
            f->used = keep;
        }
    }
}

void sl_end(struct sl_file *f, struct sl_counts *total)
{
    if (f->used || f->partial) {
        (void)process(f, f->line, f->used, f->used, !f->partial, true);
        f->used = 0;
        end_line(f);
    }
    total->files += 1;
    total->blank += f->counts.blank;
    total->comment += f->counts.comment;
    total->code += f->counts.code;
}
