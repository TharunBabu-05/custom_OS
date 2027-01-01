/* The column and line tools (task 625); see textcols.h. Self-contained, so
 * it builds for user programs and host tests alike. */
#include "textcols.h"

void *memcpy(void *, const void *, size_t);

static size_t length_of(const char *s)
{
    size_t n = 0;
    while (s[n]) { ++n; }
    return n;
}

static int compare(const char *a, size_t an, const char *b, size_t bn)
{
    size_t n = an < bn ? an : bn;
    for (size_t i = 0; i < n; ++i) {
        if (a[i] != b[i]) { return (unsigned char)a[i] < (unsigned char)b[i] ? -1 : 1; }
    }
    return an < bn ? -1 : an > bn;
}

/* paste ------------------------------------------------------------------ */

/* Decodes the delimiter list into out (a NUL byte means "no delimiter"). */
static size_t delimiter_list(const char *list, char *out, size_t capacity)
{
    size_t n = 0;
    for (; *list && n < capacity; ++list) {
        char c = *list;
        if (c == '\\' && list[1]) {
            char e = *++list;
            c = e == 'n' ? '\n' : e == 't' ? '\t' : e == '0' ? 0 : e;
        }
        out[n++] = c;
    }
    if (!n) { out[n++] = '\t'; }
    return n;
}

static bool put_delimiter(const struct tc_io *io, const char *list, size_t count, size_t index)
{
    char c = list[index % count];
    return !c || io->write(io->context, &c, 1);
}

int tc_paste(const struct tc_io *io, unsigned sources, const char *delimiters, bool serial)
{
    char list[64], line[TC_LINE_BYTES];
    size_t count = delimiter_list(delimiters, list, sizeof(list)), bytes;
    if (serial) {
        for (unsigned s = 0; s < sources; ++s) {
            size_t index = 0;
            int status;
            bool first = true;
            while ((status = io->read(io->context, s, line, &bytes)) > 0) {
                if (!first && !put_delimiter(io, list, count, index++)) { return 2; }
                if (!io->write(io->context, line, bytes)) { return 2; }
                first = false;
            }
            if (status < 0) { return 1; }
            if (!io->write(io->context, "\n", 1)) { return 2; }
        }
        return 0;
    }
    bool done[TC_SOURCES] = {0};
    for (;;) {
        bool any = false;
        /* Read the whole row first: the output stops when every source has ended. */
        static char lines[TC_SOURCES][TC_LINE_BYTES];
        size_t lengths[TC_SOURCES];
        for (unsigned s = 0; s < sources; ++s) {
            lengths[s] = 0;
            if (done[s]) { continue; }
            int status = io->read(io->context, s, lines[s], &lengths[s]);
            if (status < 0) { return 1; }
            if (!status) {
                done[s] = true;
                lengths[s] = 0;
            } else {
                any = true;
            }
        }
        if (!any) { return 0; }
        for (unsigned s = 0; s < sources; ++s) {
            if (s && !put_delimiter(io, list, count, s - 1)) { return 2; }
            if (!io->write(io->context, lines[s], lengths[s])) { return 2; }
        }
        if (!io->write(io->context, "\n", 1)) { return 2; }
    }
}

/* join ------------------------------------------------------------------- */

struct fields {
    unsigned count;
    bool overflow;
    unsigned short start[TC_FIELDS], length[TC_FIELDS];
};

/* Splits a line into fields; more than TC_FIELDS sets overflow. */
static void split(const char *line, size_t bytes, char separator, struct fields *f)
{
    f->count = 0;
    f->overflow = false;
    size_t i = 0;
    for (;;) {
        if (!separator) {
            while (i < bytes && (line[i] == ' ' || line[i] == '\t')) { ++i; }
            if (i >= bytes) { break; }
        }
        size_t start = i;
        while (i < bytes && (separator ? line[i] != separator : line[i] != ' ' && line[i] != '\t')) { ++i; }
        if (f->count == TC_FIELDS) {
            f->overflow = true;
            return;
        }
        f->start[f->count] = (unsigned short)start;
        f->length[f->count++] = (unsigned short)(i - start);
        if (i >= bytes) { break; }
        if (separator) { ++i; }
    }
}

static void key_of(const char *line, const struct fields *f, unsigned field, const char **key, size_t *bytes)
{
    if (field - 1 < f->count) {
        *key = line + f->start[field - 1];
        *bytes = f->length[field - 1];
    } else {
        *key = "";
        *bytes = 0;
    }
}

struct join_state {
    const struct tc_io *io;
    char separator;
};

static bool write_fields(const struct join_state *j, const char *line, const struct fields *f, unsigned skip)
{
    char sep = j->separator ? j->separator : ' ';
    for (unsigned i = 0; i < f->count; ++i) {
        if (i + 1 == skip) { continue; }
        if (!j->io->write(j->io->context, &sep, 1) || !j->io->write(j->io->context, line + f->start[i], f->length[i])) {
            return false;
        }
    }
    return true;
}

static bool write_unpaired(const struct join_state *j, const char *line, const struct fields *f, unsigned field)
{
    const char *key;
    size_t bytes;
    key_of(line, f, field, &key, &bytes);
    return j->io->write(j->io->context, key, bytes) && write_fields(j, line, f, field) &&
        j->io->write(j->io->context, "\n", 1);
}

int tc_join(const struct tc_io *io, unsigned field1, unsigned field2, char separator, unsigned unpaired)
{
    static char a[TC_LINE_BYTES], group[TC_GROUP][TC_LINE_BYTES];
    static struct fields fa, fgroup[TC_GROUP];
    static char b[TC_LINE_BYTES];
    static struct fields fb;
    size_t an, bn;
    struct join_state j = {io, separator};
    int ra = io->read(io->context, 0, a, &an), rb = io->read(io->context, 1, b, &bn);
    if (ra < 0 || rb < 0) { return 1; }
    if (ra) { split(a, an, separator, &fa); }
    if (rb) { split(b, bn, separator, &fb); }
    while (ra > 0 && rb > 0) {
        if (fa.overflow || fb.overflow) { return 1; }
        const char *ka, *kb;
        size_t kan, kbn;
        key_of(a, &fa, field1, &ka, &kan);
        key_of(b, &fb, field2, &kb, &kbn);
        int c = compare(ka, kan, kb, kbn);
        if (c < 0) {
            if (unpaired == 1 && !write_unpaired(&j, a, &fa, field1)) { return 2; }
            ra = io->read(io->context, 0, a, &an);
            if (ra > 0) { split(a, an, separator, &fa); }
            continue;
        }
        if (c > 0) {
            if (unpaired == 2 && !write_unpaired(&j, b, &fb, field2)) { return 2; }
            rb = io->read(io->context, 1, b, &bn);
            if (rb > 0) { split(b, bn, separator, &fb); }
            continue;
        }
        /* Collect the run of equal keys in source 2, then pair each equal line of source 1 with it. */
        char key[TC_LINE_BYTES];
        size_t key_bytes = kbn;
        memcpy(key, kb, kbn);
        unsigned n = 0;
        while (rb > 0) {
            key_of(b, &fb, field2, &kb, &kbn);
            if (compare(kb, kbn, key, key_bytes)) { break; }
            if (n == TC_GROUP) { return 1; }
            memcpy(group[n], b, bn);
            fgroup[n] = fb;
            ++n;
            rb = io->read(io->context, 1, b, &bn);
            if (rb > 0) { split(b, bn, separator, &fb); }
        }
        while (ra > 0) {
            key_of(a, &fa, field1, &ka, &kan);
            if (compare(ka, kan, key, key_bytes)) { break; }
            for (unsigned i = 0; i < n; ++i) {
                if (!io->write(io->context, key, key_bytes) || !write_fields(&j, a, &fa, field1) ||
                    !write_fields(&j, group[i], &fgroup[i], field2) || !io->write(io->context, "\n", 1)) {
                    return 2;
                }
            }
            ra = io->read(io->context, 0, a, &an);
            if (ra > 0) { split(a, an, separator, &fa); }
        }
    }
    while (unpaired == 1 && ra > 0) {
        if (!write_unpaired(&j, a, &fa, field1)) { return 2; }
        ra = io->read(io->context, 0, a, &an);
        if (ra > 0) { split(a, an, separator, &fa); }
    }
    while (unpaired == 2 && rb > 0) {
        if (!write_unpaired(&j, b, &fb, field2)) { return 2; }
        rb = io->read(io->context, 1, b, &bn);
        if (rb > 0) { split(b, bn, separator, &fb); }
    }
    return ra < 0 || rb < 0 ? 1 : 0;
}

/* comm ------------------------------------------------------------------- */

static bool comm_line(const struct tc_io *io, unsigned suppress, unsigned column, const char *line, size_t bytes)
{
    if (suppress >> column & 1) { return true; }
    for (unsigned c = 0; c < column; ++c) {
        if (!(suppress >> c & 1) && !io->write(io->context, "\t", 1)) { return false; }
    }
    return io->write(io->context, line, bytes) && io->write(io->context, "\n", 1);
}

int tc_comm(const struct tc_io *io, unsigned suppress)
{
    static char a[TC_LINE_BYTES], b[TC_LINE_BYTES];
    size_t an, bn;
    int ra = io->read(io->context, 0, a, &an), rb = io->read(io->context, 1, b, &bn);
    while (ra > 0 || rb > 0) {
        int c = ra <= 0 ? 1 : rb <= 0 ? -1 : compare(a, an, b, bn);
        if (c < 0) {
            if (!comm_line(io, suppress, 0, a, an)) { return 2; }
            ra = io->read(io->context, 0, a, &an);
        } else if (c > 0) {
            if (!comm_line(io, suppress, 1, b, bn)) { return 2; }
            rb = io->read(io->context, 1, b, &bn);
        } else {
            if (!comm_line(io, suppress, 2, a, an)) { return 2; }
            ra = io->read(io->context, 0, a, &an);
            rb = io->read(io->context, 1, b, &bn);
        }
        if (ra < 0 || rb < 0) { return 1; }
    }
    return ra < 0 || rb < 0 ? 1 : 0;
}

/* fold, expand, rev, nl -------------------------------------------------- */

static unsigned advance(unsigned column, char c)
{
    if (c == '\t') { return column + 8 - column % 8; }
    if (c == '\b') { return column ? column - 1 : 0; }
    if (c == '\r') { return 0; }
    return column + 1;
}

bool tc_fold(const char *line, size_t bytes, unsigned width, bool spaces, tc_write write, void *context)
{
    if (!width) { width = 1; }
    size_t start = 0;
    while (start < bytes) {
        unsigned column = 0;
        size_t end = start, last_blank = bytes;
        while (end < bytes) {
            unsigned next = advance(column, line[end]);
            if (next > width && end > start) { break; }
            if (line[end] == ' ' || line[end] == '\t') { last_blank = end; }
            column = next;
            ++end;
        }
        if (end < bytes && spaces && last_blank != bytes && last_blank >= start) { end = last_blank + 1; }
        if (!write(context, line + start, end - start) || !write(context, "\n", 1)) { return false; }
        start = end;
    }
    return bytes || write(context, "\n", 1);
}

bool tc_expand(const char *line, size_t bytes, const unsigned *stops, unsigned count, tc_write write, void *context)
{
    static const char spaces[] = "                                ";
    unsigned column = 0;
    for (size_t i = 0; i < bytes; ++i) {
        char c = line[i];
        if (c != '\t') {
            if (!write(context, &c, 1)) { return false; }
            column = advance(column, c);
            continue;
        }
        unsigned target = column + 1;
        if (count == 1) {
            target = column + stops[0] - column % stops[0];
        } else {
            for (unsigned s = 0; s < count; ++s) {
                if (stops[s] > column) {
                    target = stops[s];
                    break;
                }
            }
        }
        while (column < target) {
            unsigned n = target - column > 32 ? 32 : target - column;
            if (!write(context, spaces, n)) { return false; }
            column += n;
        }
    }
    return write(context, "\n", 1);
}

bool tc_rev(const char *line, size_t bytes, tc_write write, void *context)
{
    size_t end = bytes;
    while (end) {
        size_t start = end - 1;
        /* Step back over UTF-8 continuation bytes to the lead byte. */
        while (start && ((unsigned char)line[start] & 0xc0) == 0x80 && end - start < 4) { --start; }
        if (!write(context, line + start, end - start)) { return false; }
        end = start;
    }
    return write(context, "\n", 1);
}

bool tc_nl_line(struct tc_nl *nl, const char *line, size_t bytes, tc_write write, void *context)
{
    bool numbered = nl->style == 'a' || (nl->style == 't' && bytes);
    char field[64];
    unsigned width = nl->width > 60 ? 60 : nl->width;
    size_t separator_bytes = length_of(nl->separator);
    if (!numbered) {
        /* Unnumbered lines are indented like numbered ones. */
        for (unsigned i = 0; i < width; ++i) { field[i] = ' '; }
        if (!write(context, field, width)) { return false; }
        for (size_t i = 0; i < separator_bytes; ++i) {
            if (!write(context, " ", 1)) { return false; }
        }
        return write(context, line, bytes) && write(context, "\n", 1);
    }
    char digits[24];
    size_t n = 0;
    long value = nl->next;
    bool negative = value < 0;
    unsigned long magnitude = negative ? 0ul - (unsigned long)value : (unsigned long)value;
    do {
        digits[n++] = (char)('0' + magnitude % 10);
        magnitude /= 10;
    } while (magnitude);
    if (negative) { digits[n++] = '-'; }
    nl->next += nl->increment;
    size_t used = 0;
    bool left = nl->format[0] == 'l', zeros = nl->format[1] == 'z';
    size_t fill = width > n ? width - n : 0;
    if (!left) {
        for (size_t i = 0; i < fill; ++i) { field[used++] = zeros ? '0' : ' '; }
    }
    while (n) { field[used++] = digits[--n]; }
    if (left) {
        for (size_t i = 0; i < fill; ++i) { field[used++] = ' '; }
    }
    return write(context, field, used) && write(context, nl->separator, separator_bytes) &&
        write(context, line, bytes) && write(context, "\n", 1);
}
