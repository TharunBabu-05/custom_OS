/* uniq [-c] [-d|-u] [-i] [-f N] [-s N] [-w N] [file|-] (tasks 431, 695):
 * prints the first line of each run of lines that compare equal, after
 * skipping N fields (-f) and N characters (-s), comparing at most N
 * characters (-w) and ignoring case (-i), as GNU uniq does. -c prefixes
 * each line with its count. */
#include "sortkey.h"
#include "text_io.h"

static bool emit(const unsigned char *line, size_t bytes, uint64_t count, bool counts)
{
    if (counts) {
        char prefix[21];
        size_t at = sizeof(prefix) - 1;
        prefix[at] = ' ';
        do {
            prefix[--at] = (char)('0' + count % 10);
            count /= 10;
        } while (count);
        if (!text_write(prefix + at, sizeof(prefix) - at)) { return false; }
    }
    return text_write(line, bytes) && text_write("\n", 1);
}

static int unique(struct text_reader *reader, const struct uq_options *u)
{
    unsigned char lines[2][TEXT_LINE_BYTES];
    size_t bytes[2];
    bool newline;
    unsigned current = 0;
    int status = text_read_line(reader, lines[current], &bytes[current], &newline);
    if (status <= 0) { return status ? text_line_error("uniq", status) : 0; }
    uint64_t count = 1;
    for (;;) {
        unsigned next = current ^ 1;
        status = text_read_line(reader, lines[next], &bytes[next], &newline);
        if (status < 0) { return text_line_error("uniq", status); }
        if (status &&
            uq_same(u, (const char *)lines[current], bytes[current], (const char *)lines[next], bytes[next])) {
            ++count;
            continue;
        }
        if ((!u->repeated || count > 1) && (!u->single || count == 1) &&
            !emit(lines[current], bytes[current], count, u->counts)) {
            return 2;
        }
        if (!status) { return 0; }
        current = next;
        count = 1;
    }
}

int app_main(void)
{
    int64_t argc = uos_argc();
    struct uq_options u;
    uq_init(&u);
    static char args[8][64];
    unsigned file = 0, count = argc < 8 ? (unsigned)argc : 8;
    bool bad = argc > 8;
    for (unsigned at = 1; at < count && !bad; ++at) { bad = uos_arg(at, args[at], sizeof(args[at])) < 0; }
    for (unsigned at = 1; at < count && !bad; ++at) {
        if (args[at][0] != '-' || !args[at][1]) {
            bad = file != 0;
            file = at;
            continue;
        }
        bool took;
        bad = uq_argument(&u, args[at], at + 1 < count ? args[at + 1] : 0, &took) != 0;
        at += took;
    }
    if (bad || (u.repeated && u.single)) {
        uos_puts("Usage: uniq [-c] [-d|-u] [-i] [-f N] [-s N] [-w N] [file|-]\n");
        return 2;
    }
    struct text_reader reader = {.input = text_open_input(file)};
    if (reader.input < 0) {
        uos_puts("uniq: cannot open input\n");
        return 2;
    }
    return file_input_finish(reader.input, unique(&reader, &u));
}
