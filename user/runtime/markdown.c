/* umd engine (task 672); see markdown.h. Lines are slices of the input,
 * so block quotes and list items recurse on the same text with their
 * prefixes stripped. */
#include "markdown.h"

enum { MD_LINES = 4096, MD_BYTES = 65536, MD_DEPTH = 16, MD_ITEMS = 256 };

struct line {
    const char *p;
    size_t n;
};

struct out {
    md_write write;
    void *context;
    enum md_format format;
    bool failed, at_line_start;
    char prefix[MD_DEPTH * 4 + 1];
    size_t prefix_bytes;
};

/* Writes, inserting the text-mode prefix at each line start. */
static void put(struct out *o, const char *s, size_t n)
{
    if (o->failed) { return; }
    for (size_t i = 0; i < n; ++i) {
        if (o->at_line_start && o->prefix_bytes && s[i] != '\n') {
            if (!o->write(o->context, o->prefix, o->prefix_bytes)) { o->failed = true; }
        }
        o->at_line_start = false;
        size_t j = i;
        while (j < n && s[j] != '\n') { ++j; }
        if (j < n) { ++j; }
        if (!o->write(o->context, s + i, j - i)) { o->failed = true; }
        o->at_line_start = s[j - 1] == '\n';
        i = j - 1;
    }
}
static void puts_(struct out *o, const char *s)
{
    size_t n = 0;
    while (s[n]) { ++n; }
    put(o, s, n);
}
static bool html(const struct out *o) { return o->format == MD_HTML; }

static void escaped(struct out *o, const char *s, size_t n)
{
    if (!html(o)) {
        put(o, s, n);
        return;
    }
    size_t run = 0;
    for (size_t i = 0; i < n; ++i) {
        const char *e = s[i] == '&' ? "&amp;"
            : s[i] == '<'           ? "&lt;"
            : s[i] == '>'           ? "&gt;"
            : s[i] == '"'           ? "&quot;"
                                    : 0;
        if (!e) { continue; }
        put(o, s + run, i - run);
        puts_(o, e);
        run = i + 1;
    }
    put(o, s + run, n - run);
}

static bool is_space(char c) { return c == ' ' || c == '\t' || c == '\n'; }
static bool is_punct(char c)
{ return (c >= '!' && c <= '/') || (c >= ':' && c <= '@') || (c >= '[' && c <= '`') || (c >= '{' && c <= '~'); }
static bool is_alnum(char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z'); }

/* Inlines ------------------------------------------------------------------ */

static void inlines(struct out *o, const char *s, size_t n, int depth);

static size_t run_length(const char *s, size_t n, size_t at)
{
    size_t k = at;
    while (k < n && s[k] == s[at]) { ++k; }
    return k - at;
}

static bool left_flanking(const char *s, size_t n, size_t at, size_t length)
{
    char before = at ? s[at - 1] : ' ', after = at + length < n ? s[at + length] : ' ';
    if (is_space(after)) { return false; }
    if (!is_punct(after)) { return true; }
    return is_space(before) || is_punct(before);
}
static bool right_flanking(const char *s, size_t n, size_t at, size_t length)
{
    char before = at ? s[at - 1] : ' ', after = at + length < n ? s[at + length] : ' ';
    if (is_space(before)) { return false; }
    if (!is_punct(before)) { return true; }
    return is_space(after) || is_punct(after);
}
static bool can_open(const char *s, size_t n, size_t at, size_t length)
{
    if (!left_flanking(s, n, at, length)) { return false; }
    if (s[at] == '*') { return true; }
    char before = at ? s[at - 1] : ' ';
    return !right_flanking(s, n, at, length) || is_punct(before);
}
static bool can_close(const char *s, size_t n, size_t at, size_t length)
{
    if (!right_flanking(s, n, at, length)) { return false; }
    if (s[at] == '*') { return true; }
    char after = at + length < n ? s[at + length] : ' ';
    return !left_flanking(s, n, at, length) || is_punct(after);
}

/* The end of a code span starting at s[at] (a backtick run), or n. */
static size_t code_span_end(const char *s, size_t n, size_t at, size_t *open)
{
    *open = run_length(s, n, at);
    for (size_t k = at + *open; k < n;) {
        if (s[k] == '`') {
            size_t r = run_length(s, n, k);
            if (r == *open) { return k; }
            k += r;
        } else {
            ++k;
        }
    }
    return n;
}

/* Finds a closing run for the opener of char c and length need at from;
 * openers of the same character inside are skipped with their closers. */
static size_t find_closer_at(const char *s, size_t n, size_t from, char c, size_t *length, int depth);
static size_t find_closer(const char *s, size_t n, size_t from, char c, size_t *length)
{ return find_closer_at(s, n, from, c, length, 0); }
/* Nested openers are skipped recursively, at most 32 deep: deeper ones
 * count as plain text, so a crafted line cannot exhaust the stack. */
static size_t find_closer_at(const char *s, size_t n, size_t from, char c, size_t *length, int depth)
{
    for (size_t k = from; k < n;) {
        if (s[k] == '\\' && k + 1 < n) {
            k += 2;
            continue;
        }
        if (s[k] == '`') {
            size_t open, end = code_span_end(s, n, k, &open);
            k = end < n ? end + open : k + open;
            continue;
        }
        if (s[k] != c) {
            ++k;
            continue;
        }
        size_t r = run_length(s, n, k);
        if (can_close(s, n, k, r)) {
            *length = r;
            return k;
        }
        if (can_open(s, n, k, r) && depth < 32) {
            size_t inner, end = find_closer_at(s, n, k + r, c, &inner, depth + 1);
            if (end < n) {
                k = end + inner;
                continue;
            }
        }
        k += r;
    }
    return n;
}

/* Parses a link at s[at] == '['. Returns the index after it, or 0. */
static size_t parse_link(
    const char *s, size_t n, size_t at, size_t *text_end, size_t *dest, size_t *dest_end, size_t *title,
    size_t *title_end)
{
    int depth = 0;
    size_t k = at;
    for (; k < n; ++k) {
        if (s[k] == '\\') {
            ++k;
        } else if (s[k] == '`') {
            size_t open, end = code_span_end(s, n, k, &open);
            if (end < n) { k = end + open - 1; }
        } else if (s[k] == '[') {
            ++depth;
        } else if (s[k] == ']' && --depth == 0) {
            break;
        }
    }
    if (k >= n || k + 1 >= n || s[k + 1] != '(') { return 0; }
    *text_end = k;
    k += 2;
    while (k < n && is_space(s[k])) { ++k; }
    if (k < n && s[k] == '<') {
        *dest = ++k;
        while (k < n && s[k] != '>' && s[k] != '\n') { ++k; }
        if (k >= n || s[k] != '>') { return 0; }
        *dest_end = k++;
    } else {
        *dest = k;
        int parens = 0;
        while (k < n && !is_space(s[k]) && !(s[k] == ')' && parens == 0)) {
            if (s[k] == '(') { ++parens; }
            if (s[k] == ')') { --parens; }
            ++k;
        }
        *dest_end = k;
    }
    while (k < n && is_space(s[k])) { ++k; }
    *title = *title_end = 0;
    if (k < n && (s[k] == '"' || s[k] == '\'' || s[k] == '(')) {
        char close = s[k] == '(' ? ')' : s[k];
        *title = ++k;
        while (k < n && s[k] != close) { k += s[k] == '\\' ? 2 : 1; }
        if (k >= n) { return 0; }
        *title_end = k++;
        while (k < n && is_space(s[k])) { ++k; }
    }
    return k < n && s[k] == ')' ? k + 1 : 0;
}

static bool autolink(const char *s, size_t n, size_t at, size_t *end)
{
    size_t k = at + 1, scheme = 0;
    while (k < n && (is_alnum(s[k]) || s[k] == '+' || s[k] == '.' || s[k] == '-')) {
        ++k;
        ++scheme;
    }
    if (scheme < 2 || scheme > 32 || k >= n || s[k] != ':' || !((s[at + 1] | 32) >= 'a' && (s[at + 1] | 32) <= 'z')) {
        return false;
    }
    while (k < n && s[k] != '>' && s[k] != '<' && !is_space(s[k])) { ++k; }
    if (k >= n || s[k] != '>') { return false; }
    *end = k;
    return true;
}

/* Link destinations and titles with backslash escapes removed. */
static void unescaped(struct out *o, const char *s, size_t n)
{
    for (size_t i = 0; i < n; ++i) {
        if (s[i] == '\\' && i + 1 < n && is_punct(s[i + 1])) { ++i; }
        escaped(o, s + i, 1);
    }
}

static void inlines(struct out *o, const char *s, size_t n, int depth)
{
    size_t run = 0;
    for (size_t i = 0; i < n;) {
        char c = s[i];
        size_t end, open;
        if (c == '\\' && i + 1 < n && (is_punct(s[i + 1]) || s[i + 1] == '\n')) {
            escaped(o, s + run, i - run);
            if (s[i + 1] == '\n') {
                puts_(o, html(o) ? "<br />\n" : "\n");
            } else {
                escaped(o, s + i + 1, 1);
            }
            i += 2;
            run = i;
            continue;
        }
        if (c == '`' && (end = code_span_end(s, n, i, &open)) < n) {
            escaped(o, s + run, i - run);
            size_t a = i + open, b = end;
            bool all_space = true;
            for (size_t k = a; k < b; ++k) { all_space = all_space && (s[k] == ' ' || s[k] == '\n'); }
            if (!all_space && b - a >= 2 && (s[a] == ' ' || s[a] == '\n') && (s[b - 1] == ' ' || s[b - 1] == '\n')) {
                ++a;
                --b;
            }
            puts_(o, html(o) ? "<code>" : "");
            for (size_t k = a; k < b; ++k) { escaped(o, s[k] == '\n' ? " " : s + k, 1); }
            puts_(o, html(o) ? "</code>" : "");
            i = end + open;
            run = i;
            continue;
        }
        if (c == '<' && autolink(s, n, i, &end)) {
            escaped(o, s + run, i - run);
            if (html(o)) {
                puts_(o, "<a href=\"");
                escaped(o, s + i + 1, end - i - 1);
                puts_(o, "\">");
            }
            escaped(o, s + i + 1, end - i - 1);
            puts_(o, html(o) ? "</a>" : "");
            i = end + 1;
            run = i;
            continue;
        }
        size_t text_end, dest, dest_end, title, title_end, after;
        if (c == '[' && depth < MD_DEPTH &&
            (after = parse_link(s, n, i, &text_end, &dest, &dest_end, &title, &title_end))) {
            escaped(o, s + run, i - run);
            if (html(o)) {
                puts_(o, "<a href=\"");
                unescaped(o, s + dest, dest_end - dest);
                puts_(o, "\"");
                if (title_end > title) {
                    puts_(o, " title=\"");
                    unescaped(o, s + title, title_end - title);
                    puts_(o, "\"");
                }
                puts_(o, ">");
            }
            inlines(o, s + i + 1, text_end - i - 1, depth + 1);
            if (html(o)) {
                puts_(o, "</a>");
            } else {
                puts_(o, " (");
                put(o, s + dest, dest_end - dest);
                puts_(o, ")");
            }
            i = after;
            run = i;
            continue;
        }
        if ((c == '*' || c == '_') && depth < MD_DEPTH) {
            size_t r = run_length(s, n, i), length;
            if (can_open(s, n, i, r)) {
                size_t close = find_closer(s, n, i + r, c, &length);
                if (close < n) {
                    size_t use = r >= 3 && length >= 3 ? 3 : r >= 2 && length >= 2 ? 2 : 1;
                    escaped(o, s + run, i + r - use - run);
                    const char *start = use == 3 ? "<em><strong>" : use == 2 ? "<strong>" : "<em>";
                    const char *stop = use == 3 ? "</strong></em>" : use == 2 ? "</strong>" : "</em>";
                    puts_(o, html(o) ? start : "");
                    inlines(o, s + i + r, close - i - r, depth + 1);
                    puts_(o, html(o) ? stop : "");
                    /* Unused delimiters of the closing run stay literal. */
                    escaped(o, s + close + use, length - use);
                    i = close + length;
                    run = i;
                    continue;
                }
            }
            i += r;
            continue;
        }
        if (c == '\n') {
            /* Two spaces before a newline make a hard break. */
            size_t spaces = 0;
            while (spaces < i - run && s[i - 1 - spaces] == ' ') { ++spaces; }
            escaped(o, s + run, i - run - spaces);
            puts_(o, spaces >= 2 && html(o) ? "<br />\n" : "\n");
            ++i;
            run = i;
            continue;
        }
        ++i;
    }
    escaped(o, s + run, n - run);
}

/* Blocks -------------------------------------------------------------------- */

static size_t indent_of(const struct line *l)
{
    size_t k = 0;
    while (k < l->n && l->p[k] == ' ') { ++k; }
    return k;
}
static bool blank(const struct line *l) { return indent_of(l) == l->n; }

static bool thematic(const struct line *l)
{
    size_t k = indent_of(l), count = 0;
    if (k > 3 || k >= l->n) { return false; }
    char c = l->p[k];
    if (c != '*' && c != '-' && c != '_') { return false; }
    for (; k < l->n; ++k) {
        if (l->p[k] == c) {
            ++count;
        } else if (l->p[k] != ' ' && l->p[k] != '\t') {
            return false;
        }
    }
    return count >= 3;
}

static int atx(const struct line *l, size_t *start, size_t *end)
{
    size_t k = indent_of(l), level = 0;
    if (k > 3) { return 0; }
    while (k < l->n && l->p[k] == '#' && level < 7) {
        ++k;
        ++level;
    }
    if (!level || level > 6 || (k < l->n && l->p[k] != ' ' && l->p[k] != '\t')) { return 0; }
    while (k < l->n && (l->p[k] == ' ' || l->p[k] == '\t')) { ++k; }
    size_t e = l->n;
    while (e > k && (l->p[e - 1] == ' ' || l->p[e - 1] == '\t')) { --e; }
    size_t h = e;
    while (h > k && l->p[h - 1] == '#') { --h; }
    if (h == k || l->p[h - 1] == ' ' || l->p[h - 1] == '\t') {
        e = h;
        while (e > k && (l->p[e - 1] == ' ' || l->p[e - 1] == '\t')) { --e; }
    }
    *start = k;
    *end = e;
    return (int)level;
}

/* A fence opener: its character and length, and the info string. */
static bool fence(const struct line *l, char *c, size_t *length, size_t *info, size_t *info_end)
{
    size_t k = indent_of(l);
    if (k > 3 || k >= l->n || (l->p[k] != '`' && l->p[k] != '~')) { return false; }
    *c = l->p[k];
    size_t r = 0;
    while (k < l->n && l->p[k] == *c) {
        ++k;
        ++r;
    }
    if (r < 3) { return false; }
    while (k < l->n && l->p[k] == ' ') { ++k; }
    size_t e = k;
    while (e < l->n && l->p[e] != ' ') {
        if (*c == '`' && l->p[e] == '`') { return false; }
        ++e;
    }
    *length = r;
    *info = k;
    *info_end = e;
    return true;
}

/* A list marker: returns the content offset, or 0. */
static size_t list_marker(const struct line *l, bool *ordered, char *kind, unsigned long *start)
{
    size_t k = indent_of(l);
    if (k > 3 || k >= l->n) { return 0; }
    char c = l->p[k];
    if (c == '-' || c == '+' || c == '*') {
        *ordered = false;
        *kind = c;
        ++k;
    } else {
        unsigned long v = 0;
        size_t d = 0;
        while (k < l->n && l->p[k] >= '0' && l->p[k] <= '9' && d < 9) {
            v = v * 10 + (unsigned long)(l->p[k++] - '0');
            ++d;
        }
        if (!d || k >= l->n || (l->p[k] != '.' && l->p[k] != ')')) { return 0; }
        *ordered = true;
        *kind = l->p[k++];
        *start = v;
    }
    if (k == l->n) { return k; }
    if (l->p[k] != ' ') { return 0; }
    size_t spaces = 0;
    while (k + spaces < l->n && l->p[k + spaces] == ' ') { ++spaces; }
    return k + (spaces >= 5 || k + spaces == l->n ? 1 : spaces);
}

static bool starts_block(const struct line *l, bool in_paragraph)
{
    size_t a, b, e;
    char c;
    bool ordered;
    char kind;
    unsigned long start = 1;
    if (thematic(l) || atx(l, &a, &b) || fence(l, &c, &a, &b, &e)) { return true; }
    size_t k = indent_of(l);
    if (k <= 3 && k < l->n && l->p[k] == '>') { return true; }
    size_t content = list_marker(l, &ordered, &kind, &start);
    /* An empty item or an ordered list not starting at 1 cannot interrupt a paragraph. */
    return content && (!in_paragraph || (content < l->n && (!ordered || start == 1)));
}

static void blocks(struct out *o, const struct line *lines, size_t count, bool tight, int depth);

static void paragraph(struct out *o, const struct line *lines, size_t count, bool tight, int depth, int heading)
{
    static char buffer[MD_BYTES];
    size_t used = 0;
    for (size_t i = 0; i < count; ++i) {
        size_t k = indent_of(&lines[i]);
        size_t n = lines[i].n - k;
        if (used + n + 1 >= sizeof(buffer)) { break; }
        for (size_t j = 0; j < n; ++j) { buffer[used + j] = lines[i].p[k + j]; }
        used += n;
        if (i + 1 < count) { buffer[used++] = '\n'; }
    }
    while (used && (buffer[used - 1] == ' ' || buffer[used - 1] == '\t')) { --used; }
    (void)depth;
    if (heading) {
        char tag[6] = {'<', 'h', (char)('0' + heading), '>', 0};
        char close[7] = {'<', '/', 'h', (char)('0' + heading), '>', '\n', 0};
        puts_(o, html(o) ? tag : "");
        /* Headings render inlines from a copy: the buffer is reused by nested calls. */
        static char copy[MD_BYTES];
        for (size_t i = 0; i < used; ++i) { copy[i] = buffer[i]; }
        inlines(o, copy, used, 0);
        if (html(o)) {
            puts_(o, close);
        } else {
            puts_(o, "\n");
            for (size_t i = 0; i < used && i < 80; ++i) { puts_(o, heading == 1 ? "=" : "-"); }
            puts_(o, "\n\n");
        }
        return;
    }
    static char copy[MD_BYTES];
    for (size_t i = 0; i < used; ++i) { copy[i] = buffer[i]; }
    puts_(o, html(o) && !tight ? "<p>" : "");
    inlines(o, copy, used, 0);
    puts_(o, html(o) ? (tight ? "" : "</p>\n") : (tight ? "" : "\n\n"));
}

static void
code_block(struct out *o, const struct line *lines, size_t count, size_t strip, const char *info, size_t info_bytes)
{
    if (html(o)) {
        puts_(o, "<pre><code");
        if (info_bytes) {
            puts_(o, " class=\"language-");
            escaped(o, info, info_bytes);
            puts_(o, "\"");
        }
        puts_(o, ">");
    }
    for (size_t i = 0; i < count; ++i) {
        size_t k = 0;
        while (k < strip && k < lines[i].n && lines[i].p[k] == ' ') { ++k; }
        puts_(o, html(o) ? "" : "    ");
        escaped(o, lines[i].p + k, lines[i].n - k);
        puts_(o, "\n");
    }
    puts_(o, html(o) ? "</code></pre>\n" : "\n");
}

static void list(struct out *o, const struct line *lines, size_t count, size_t *consumed, int depth)
{
    static struct line items[MD_DEPTH][MD_LINES];
    bool ordered, first_ordered = false;
    char kind, first_kind = 0;
    unsigned long start = 1, first_start = 1;
    size_t i = 0, item_count = 0;
    bool loose = false, pending_blank = false;
    /* First pass: find the extent and whether the list is loose. */
    size_t ends[MD_ITEMS], begins[MD_ITEMS], widths[MD_ITEMS];
    while (i < count && item_count < MD_ITEMS) {
        size_t content = list_marker(&lines[i], &ordered, &kind, &start);
        if (!content || (item_count && (ordered != first_ordered || kind != first_kind))) { break; }
        if (!item_count) {
            first_ordered = ordered;
            first_kind = kind;
            first_start = start;
        }
        if (pending_blank) { loose = true; }
        size_t width = content, j = i + 1;
        bool blank_inside = false, trailing_blank = false;
        while (j < count) {
            if (blank(&lines[j])) {
                trailing_blank = true;
                ++j;
                continue;
            }
            if (indent_of(&lines[j]) >= width) {
                if (trailing_blank) { blank_inside = true; }
                trailing_blank = false;
                ++j;
                continue;
            }
            bool next_ordered;
            char next_kind;
            unsigned long next_start;
            if (list_marker(&lines[j], &next_ordered, &next_kind, &next_start)) { break; }
            if (!trailing_blank && !starts_block(&lines[j], true) && !thematic(&lines[j])) {
                ++j; /* a lazy continuation line */
                continue;
            }
            break;
        }
        if (blank_inside) { loose = true; }
        begins[item_count] = i;
        widths[item_count] = width;
        ends[item_count] = j;
        pending_blank = trailing_blank;
        ++item_count;
        i = j;
    }
    /* Trailing blank lines after the last item do not make the list loose. */
    *consumed = i;
    if (html(o)) {
        if (first_ordered && first_start != 1) {
            char number[32];
            size_t n = sizeof(number);
            number[--n] = 0;
            unsigned long v = first_start;
            do {
                number[--n] = (char)('0' + v % 10);
                v /= 10;
            } while (v);
            puts_(o, "<ol start=\"");
            puts_(o, number + n);
            puts_(o, "\">\n");
        } else {
            puts_(o, first_ordered ? "<ol>\n" : "<ul>\n");
        }
    }
    for (size_t it = 0; it < item_count; ++it) {
        size_t b = begins[it], e = ends[it], w = widths[it], n = 0;
        while (e > b + 1 && blank(&lines[e - 1])) { --e; }
        struct line *slice = items[depth < MD_DEPTH ? depth : MD_DEPTH - 1];
        slice[n].p = lines[b].p + (w < lines[b].n ? w : lines[b].n);
        slice[n].n = w < lines[b].n ? lines[b].n - w : 0;
        ++n;
        for (size_t k = b + 1; k < e && n < MD_LINES; ++k, ++n) {
            size_t strip = indent_of(&lines[k]) >= w ? w : indent_of(&lines[k]);
            slice[n].p = lines[k].p + (strip < lines[k].n ? strip : lines[k].n);
            slice[n].n = strip < lines[k].n ? lines[k].n - strip : 0;
        }
        if (html(o)) {
            puts_(o, loose ? "<li>\n" : "<li>");
        } else {
            char marker[24];
            size_t m = 0;
            if (first_ordered) {
                unsigned long v = first_start + it;
                char digits[20];
                size_t d = 0;
                do {
                    digits[d++] = (char)('0' + v % 10);
                    v /= 10;
                } while (v);
                while (d) { marker[m++] = digits[--d]; }
                marker[m++] = '.';
            } else {
                marker[m++] = '*';
            }
            marker[m++] = ' ';
            put(o, marker, m);
        }
        size_t saved = o->prefix_bytes;
        if (!html(o) && o->prefix_bytes + 3 < sizeof(o->prefix)) {
            for (int s = 0; s < 3; ++s) { o->prefix[o->prefix_bytes++] = ' '; }
        }
        blocks(o, slice, n, !loose, depth + 1);
        o->prefix_bytes = saved;
        puts_(o, html(o) ? "</li>\n" : (loose ? "" : "\n"));
    }
    puts_(o, html(o) ? (first_ordered ? "</ol>\n" : "</ul>\n") : "\n");
}

static void blocks(struct out *o, const struct line *lines, size_t count, bool tight, int depth)
{
    static struct line quoted[MD_DEPTH][MD_LINES];
    bool first = true, after_tight_paragraph = false;
    for (size_t i = 0; i < count && !o->failed;) {
        const struct line *l = &lines[i];
        if (blank(l)) {
            ++i;
            continue;
        }
        /* In a tight list item, a block after a paragraph starts on a new line. */
        if (tight && html(o)) {
            bool is_paragraph = false;
            size_t a, b, e;
            char c;
            is_paragraph = !thematic(l) && !atx(l, &a, &b) && !fence(l, &c, &a, &b, &e) && indent_of(l) < 4 &&
                !starts_block(l, false);
            if (after_tight_paragraph || (first && !is_paragraph)) { puts_(o, "\n"); }
            after_tight_paragraph = false;
        }
        first = false;
        size_t start, end, info, info_end, length;
        char c;
        int level;
        if (indent_of(l) >= 4) {
            size_t j = i;
            while (j < count && (blank(&lines[j]) || indent_of(&lines[j]) >= 4)) { ++j; }
            size_t e = j;
            while (e > i && blank(&lines[e - 1])) { --e; }
            code_block(o, lines + i, e - i, 4, NULL, 0);
            i = j;
        } else if (fence(l, &c, &length, &info, &info_end)) {
            size_t fence_indent = indent_of(l), j = i + 1;
            for (; j < count; ++j) {
                size_t k = indent_of(&lines[j]), r = 0;
                while (k + r < lines[j].n && lines[j].p[k + r] == c) { ++r; }
                bool closes = k <= 3 && r >= length;
                for (size_t t = k + r; closes && t < lines[j].n; ++t) { closes = lines[j].p[t] == ' '; }
                if (closes) { break; }
            }
            code_block(o, lines + i + 1, j - i - 1, fence_indent, l->p + info, info_end - info);
            i = j < count ? j + 1 : j;
        } else if ((level = atx(l, &start, &end))) {
            struct line content = {l->p + start, end - start};
            paragraph(o, &content, 1, false, depth, level);
            ++i;
        } else if (thematic(l)) {
            puts_(o, html(o) ? "<hr />\n" : "----\n\n");
            ++i;
        } else if (indent_of(l) <= 3 && l->p[indent_of(l)] == '>') {
            size_t n = 0, j = i;
            struct line *slice = quoted[depth < MD_DEPTH ? depth : MD_DEPTH - 1];
            while (j < count && n < MD_LINES) {
                size_t k = indent_of(&lines[j]);
                if (k <= 3 && k < lines[j].n && lines[j].p[k] == '>') {
                    ++k;
                    if (k < lines[j].n && lines[j].p[k] == ' ') { ++k; }
                    slice[n].p = lines[j].p + k;
                    slice[n++].n = lines[j].n - k;
                } else if (!blank(&lines[j]) && n && !blank(&slice[n - 1]) && !starts_block(&lines[j], true)) {
                    slice[n++] = lines[j]; /* a lazy continuation line */
                } else {
                    break;
                }
                ++j;
            }
            puts_(o, html(o) ? "<blockquote>\n" : "");
            size_t saved = o->prefix_bytes;
            if (!html(o) && o->prefix_bytes + 2 < sizeof(o->prefix)) {
                o->prefix[o->prefix_bytes++] = '>';
                o->prefix[o->prefix_bytes++] = ' ';
            }
            if (depth < MD_DEPTH - 1) { blocks(o, slice, n, false, depth + 1); }
            o->prefix_bytes = saved;
            puts_(o, html(o) ? "</blockquote>\n" : "");
            i = j;
        } else if (starts_block(l, false)) {
            size_t used = 0;
            if (depth < MD_DEPTH - 1) { list(o, lines + i, count - i, &used, depth); }
            i += used ? used : 1;
        } else {
            size_t j = i + 1;
            int setext = 0;
            for (; j < count; ++j) {
                if (blank(&lines[j])) { break; }
                size_t k = indent_of(&lines[j]);
                if (k <= 3 && k < lines[j].n && (lines[j].p[k] == '=' || lines[j].p[k] == '-')) {
                    char u = lines[j].p[k];
                    size_t t = k;
                    while (t < lines[j].n && lines[j].p[t] == u) { ++t; }
                    while (t < lines[j].n && lines[j].p[t] == ' ') { ++t; }
                    if (t == lines[j].n) {
                        setext = u == '=' ? 1 : 2;
                        break;
                    }
                }
                if (starts_block(&lines[j], true)) { break; }
            }
            paragraph(o, lines + i, j - i, tight && !setext, depth, setext);
            after_tight_paragraph = tight && !setext;
            i = setext ? j + 1 : j;
        }
    }
}

bool md_render(const char *text, size_t bytes, enum md_format format, md_write write, void *context)
{
    static struct line lines[MD_LINES];
    if (bytes > MD_BYTES) { return false; }
    size_t count = 0;
    for (size_t at = 0; at < bytes && count < MD_LINES;) {
        size_t end = at;
        while (end < bytes && text[end] != '\n') { ++end; }
        size_t n = end - at;
        if (n && text[at + n - 1] == '\r') { --n; }
        lines[count].p = text + at;
        lines[count++].n = n;
        at = end + 1;
    }
    struct out o = {.write = write, .context = context, .format = format, .at_line_start = true};
    blocks(&o, lines, count, false, 0);
    return !o.failed;
}
