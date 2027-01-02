/* uihex (task 699): records written and read against Python-built files
 * (scripts/hexrec-vectors.py), Wikipedia's examples, round trips and
 * refused input. */
#include "hexrec.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static char output[1 << 20];
static size_t used;
static bool collect(void *context, const char *data, size_t bytes)
{
    (void)context;
    if (bytes > sizeof(output) - used) { return false; }
    memcpy(output + used, data, bytes);
    used += bytes;
    return true;
}
static unsigned failed, total;
static void check(bool ok, const char *what, unsigned line)
{
    ++total;
    if (!ok) {
        printf("FAIL %s (vector line %u)\n", what, line);
        ++failed;
    }
}
static size_t unhex(char *out, const char *hex)
{
    size_t n = 0;
    if (hex[0] == '-') { return 0; }
    for (; hex[0] && hex[1]; hex += 2) {
        unsigned v;
        sscanf(hex, "%2x", &v);
        out[n++] = (char)v;
    }
    return n;
}
static struct hr_page pages[64];
static struct hr_image image;
static struct hr_reader reader;
/* Reads text into the image in pieces; the error, or NULL. */
static const char *read_text(const char *text, size_t bytes, size_t piece)
{
    hr_image_init(&image, pages, sizeof(pages) / sizeof(*pages));
    hr_reader_init(&reader);
    bool ok = true;
    for (size_t at = 0; ok && at < bytes; at += piece) {
        ok = hr_reader_feed(&reader, text + at, bytes - at < piece ? bytes - at : piece, hr_image_put, &image);
    }
    ok = ok && hr_reader_end(&reader, hr_image_put, &image);
    if (ok) { return NULL; }
    return reader.error ? reader.error : image.error ? image.error : "no error set";
}
static bool refused(const char *text, const char *error, unsigned long line)
{
    const char *got = read_text(text, strlen(text), 5);
    bool ok = got && !strcmp(got, error) && reader.line_number == line;
    if (!ok) { printf("  got %s at line %lu\n", got ? got : "success", reader.line_number); }
    return ok;
}

int main(int argc, char **argv)
{
    if (argc != 2) { return 2; }
    FILE *file = fopen(argv[1], "r");
    if (!file) { return 2; }
    static char line[1 << 20], data[1 << 17], text[1 << 19], header[128];
    unsigned number = 0, vectors = 0;
    while (fgets(line, sizeof(line), file)) {
        ++number;
        ++vectors;
        char *field[10];
        unsigned count = 0;
        for (char *p = strtok(line, " \n"); p && count < 10; p = strtok(NULL, " \n")) { field[count++] = p; }
        if (field[0][0] == 'W' && count == 9) {
            enum hr_format format = !strcmp(field[1], "ihex") ? HR_IHEX : HR_SREC;
            unsigned reclen = (unsigned)strtoul(field[2], NULL, 10), width = (unsigned)strtoul(field[3], NULL, 10);
            uint32_t address = (uint32_t)strtoul(field[4], NULL, 16);
            bool have_start = field[5][0] != '-';
            uint32_t start = have_start ? (uint32_t)strtoul(field[5], NULL, 16) : 0;
            header[unhex(header, field[6])] = 0;
            size_t bytes = unhex(data, field[7]), text_bytes = unhex(text, field[8]);
            for (size_t piece = 1; piece <= 1u << 16; piece *= 37) {
                struct hr_writer writer;
                used = 0;
                hr_writer_init(&writer, format, reclen, width);
                bool ok = hr_write_begin(&writer, header, collect, NULL);
                for (size_t at = 0; ok && at < bytes; at += piece) {
                    size_t n = bytes - at < piece ? bytes - at : piece;
                    ok = hr_write_data(&writer, address + (uint32_t)at, (const uint8_t *)data + at, n, collect, NULL);
                }
                ok = ok && hr_write_end(&writer, have_start, start, collect, NULL);
                check(ok && used == text_bytes && !memcmp(output, text, used), "writing", number);
            }
            /* Read back: the same bytes and start, and written again the same text. */
            const char *error = read_text(text, text_bytes, 61);
            uint32_t low = 0;
            uint64_t end = 0;
            used = 0;
            check(
                !error && reader.have_start == have_start && reader.start == start &&
                    (!bytes ||
                     (hr_image_range(&image, &low, &end) && low == address && end == address + bytes &&
                      hr_image_binary(&image, 0, collect, NULL) && used == bytes && !memcmp(output, data, bytes))),
                "reading back", number);
            struct hr_writer writer;
            used = 0;
            hr_writer_init(&writer, format, reclen, width);
            check(
                hr_write_begin(&writer, reader.header, collect, NULL) &&
                    hr_image_emit(&image, &writer, collect, NULL) &&
                    hr_write_end(&writer, reader.have_start, reader.start, collect, NULL) && used == text_bytes &&
                    !memcmp(output, text, used),
                "records to records", number);
        } else if (field[0][0] == 'R' && count == 6) {
            uint8_t fill = (uint8_t)strtoul(field[1], NULL, 16);
            size_t text_bytes = unhex(text, field[2]), bytes = unhex(data, field[4]);
            uint32_t want_low = (uint32_t)strtoul(field[3], NULL, 16),
                     want_start = (uint32_t)strtoul(field[5], NULL, 16);
            for (size_t piece = 1; piece <= 1u << 16; piece *= 64) {
                const char *error = read_text(text, text_bytes, piece);
                uint32_t low = 0;
                uint64_t end = 0;
                used = 0;
                check(
                    !error && hr_image_range(&image, &low, &end) && low == want_low && end == want_low + bytes &&
                        reader.have_start && reader.start == want_start &&
                        hr_image_binary(&image, fill, collect, NULL) && used == bytes && !memcmp(output, data, bytes),
                    "reading", number);
                if (error) { printf("  %s at line %lu\n", error, reader.line_number); }
            }
        } else {
            return 2;
        }
    }
    fclose(file);
    /* Wikipedia's Intel HEX and S-record examples. */
    static const char wiki_ihex[] = ":10010000214601360121470136007EFE09D2190140\n"
                                    ":100110002146017E17C20001FF5F16002148011928\n"
                                    ":10012000194E79234623965778239EDA3F01B2CAA7\n"
                                    ":100130003F0156702B5E712B722B732146013421C7\n"
                                    ":00000001FF\n";
    static const char wiki_data[] = "214601360121470136007EFE09D21901"
                                    "2146017E17C20001FF5F160021480119"
                                    "194E79234623965778239EDA3F01B2CA"
                                    "3F0156702B5E712B722B732146013421";
    {
        uint32_t low = 0;
        uint64_t end = 0;
        size_t bytes = unhex(data, wiki_data);
        used = 0;
        check(
            !read_text(wiki_ihex, strlen(wiki_ihex), 10) && hr_image_range(&image, &low, &end) && low == 0x100 &&
                end == 0x140 && hr_image_binary(&image, 0, collect, NULL) && used == bytes &&
                !memcmp(output, data, bytes) && !reader.have_start,
            "Wikipedia Intel HEX", 0);
    }
    static const char wiki_srec[] = "S00F000068656C6C6F202020202000003C\n"
                                    "S11F00007C0802A6900100049421FFF07C6C1B787C8C23783C6000003863000026\n"
                                    "S11F001C4BFFFFE5398000007D83637880010014382100107C0803A64E800020E9\n"
                                    "S111003848656C6C6F20776F726C642E0A0042\n"
                                    "S5030003F9\n"
                                    "S9030000FC\n";
    {
        uint32_t low = 1;
        uint64_t end = 0;
        used = 0;
        check(
            !read_text(wiki_srec, strlen(wiki_srec), 3) && hr_image_range(&image, &low, &end) && low == 0 &&
                end == 0x46 && hr_image_binary(&image, 0, collect, NULL) && used == 0x46 &&
                !memcmp(output + 0x38, "Hello world.\n", 13) && !memcmp(reader.header, "hello     ", 10) &&
                !reader.have_start,
            "Wikipedia S-records", 0);
    }
    /* A changed checksum digit in any line is refused at that line. */
    for (int format = 0; format < 2; ++format) {
        const char *sample = format ? wiki_srec : wiki_ihex;
        unsigned lines = 0;
        for (const char *p = sample; *p; ++p) { lines += *p == '\n'; }
        for (unsigned k = 0; k < lines; ++k) {
            static char changed[1024];
            strcpy(changed, sample);
            char *at = changed;
            for (unsigned i = 0; i <= k; ++i) { at = strchr(at, '\n') + 1; }
            at[-2] = at[-2] == '0' ? '1' : '0';
            check(refused(changed, "bad checksum", k + 1), "changed checksum", k + 1);
        }
    }
    check(refused(":10010000214601360121470136007EFE09D219014G\n", "bad hex digit", 1), "bad digit", 0);
    check(refused(":1001000021460136012147013600\n", "bad length", 1), "short record", 0);
    check(refused(":0100000000FE\n:00000001FF\n", "bad checksum", 1), "checksum", 0);
    check(refused(":00000006FA\n", "unknown record type", 1), "type 06", 0);
    check(refused(":0100000001FE\n", "no end record", 1), "no end record", 0);
    check(refused(":00000001FF\n:0100000001FE\n", "record after the end", 2), "after the end", 0);
    check(refused("S1050000414277\n:00000001FF\n", "mixed formats", 2), "mixed formats", 0);
    check(refused("garbage\n", "not a record", 1), "not a record", 0);
    check(refused("S1050000414277\nS5030002FA\n", "record count mismatch", 2), "S5 count", 0);
    check(refused("S4030000FC\n", "unknown record type", 1), "S4", 0);
    check(refused(":0100000041BE\n:0100000042BD\n:00000001FF\n", "data given twice differs", 2), "overlap", 0);
    check(!read_text(":0100000041BE\n:0100000041BE\n\n:00000001FF\n", 41, 7), "same data twice", 0);
    check(refused(":02000004FFFFFC\n:02FFFF00AABB9B\n:00000001FF\n", "address overflow", 2), "overflow", 0);
    {
        /* More pages than the image has: one byte in each of 65 upper halves. */
        static char many[65 * 40 + 20];
        size_t n = 0;
        for (unsigned page = 0; page < 65; ++page) {
            n += (size_t)sprintf(many + n, ":02000004%04X%02X\n:0100000055AA\n", page, (unsigned)(-(6 + page) & 255));
        }
        strcpy(many + n, ":00000001FF\n");
        check(refused(many, "image full", 130), "image full", 0);
    }
    {
        struct hr_writer writer;
        used = 0;
        hr_writer_init(&writer, HR_SREC, 16, 2);
        uint8_t byte = 1;
        check(
            hr_write_begin(&writer, "", collect, NULL) && !hr_write_data(&writer, 0x10000, &byte, 1, collect, NULL),
            "S1 past 64 KiB", 0);
        check(
            hr_srec_width(0x10000) == 2 && hr_srec_width(0x10001) == 3 && hr_srec_width(0x1000001) == 4,
            "S-record widths", 0);
    }
    if (failed) {
        printf("%u of %u hexrec cases failed\n", failed, total);
        return 1;
    }
    printf(
        "PASS: %u hexrec cases (%u Python vectors, Wikipedia's examples, round trips, refused input).\n", total,
        vectors);
    return 0;
}
