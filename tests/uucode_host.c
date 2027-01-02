/* uuencode and uudecode (task 697): encodings checked against Python's
 * binascii (scripts/uucode-vectors.py), round trips and malformed input. */
#include "uucode.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static char output[65536];
static size_t used;
static char names[4][UU_NAME_MAX + 1];
static unsigned modes[4], begun;
static bool collect(void *context, const char *data, size_t bytes)
{
    (void)context;
    if (bytes > sizeof(output) - used) { return false; }
    memcpy(output + used, data, bytes);
    used += bytes;
    return true;
}
static bool begin(void *context, const char *name, unsigned mode)
{
    (void)context;
    if (begun < 4) {
        strcpy(names[begun], name);
        modes[begun] = mode;
    }
    ++begun;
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
static bool encode(bool base64, const char *data, size_t bytes, size_t piece)
{
    struct uu_encoder e;
    used = 0;
    bool ok = uu_encode_begin(&e, base64, 0644, "f", collect, NULL);
    for (size_t at = 0; ok && at < bytes; at += piece) {
        ok = uu_encode_feed(
            &e, (const unsigned char *)data + at, bytes - at < piece ? bytes - at : piece, collect, NULL);
    }
    return ok && uu_encode_end(&e, collect, NULL);
}
static bool decode(struct uu_decoder *d, const char *text, size_t bytes, size_t piece)
{
    used = begun = 0;
    uu_decode_init(d);
    bool ok = true;
    for (size_t at = 0; ok && at < bytes; at += piece) {
        ok = uu_decode_feed(d, text + at, bytes - at < piece ? bytes - at : piece, begin, collect, NULL);
    }
    return ok && uu_decode_end(d, begin, collect, NULL);
}
static bool decodes_to(const char *text, const char *want, size_t want_bytes)
{
    static struct uu_decoder d;
    return decode(&d, text, strlen(text), 5) && used == want_bytes && !memcmp(output, want, want_bytes);
}
static bool refused(const char *text, const char *error)
{
    static struct uu_decoder d;
    bool ok = decode(&d, text, strlen(text), 3);
    if (!ok && d.error && strcmp(d.error, error)) { printf("  error was: %s\n", d.error); }
    return !ok && d.error && !strcmp(d.error, error);
}

int main(int argc, char **argv)
{
    if (argc != 2) { return 2; }
    FILE *file = fopen(argv[1], "r");
    if (!file) { return 2; }
    static char line[200000], source[65536], expected[65536];
    static struct uu_decoder d;
    unsigned number = 0, vectors = 0;
    while (fgets(line, sizeof(line), file)) {
        ++number;
        char kind = line[0], *first = line + 2, *second = strchr(first, ' ');
        if (!second) { return 2; }
        *second++ = 0;
        second[strcspn(second, "\n")] = 0;
        size_t source_bytes = unhex(source, first), expected_bytes = unhex(expected, second);
        ++vectors;
        if (kind == 'E' || kind == 'B') {
            for (size_t piece = 1; piece <= 4096; piece *= 64) {
                check(
                    encode(kind == 'B', source, source_bytes, piece) && used == expected_bytes &&
                        !memcmp(output, expected, used),
                    kind == 'B' ? "base64 encoding" : "traditional encoding", number);
            }
            /* And back. */
            memcpy(source, output, used);
            check(
                decode(&d, source, used, 7) && used == source_bytes && begun == 1 && !strcmp(names[0], "f") &&
                    modes[0] == 0644,
                "round trip", number);
        } else {
            for (size_t piece = 1; piece <= 4096; piece *= 64) {
                check(
                    decode(&d, source, source_bytes, piece) && used == expected_bytes &&
                        !memcmp(output, expected, used) && begun == 1,
                    "decoding", number);
            }
        }
    }
    fclose(file);
    /* Names with spaces, other modes, and two files in one input. */
    check(
        decodes_to("begin 755 my file.txt\n#86)C\n`\nend\nbegin-base64 600 b\nYWJj\n====\n", "abcabc", 6) &&
            begun == 2 && !strcmp(names[0], "my file.txt") && modes[0] == 0755 && !strcmp(names[1], "b") &&
            modes[1] == 0600,
        "two files", 0);
    check(decodes_to("begin 644 x\n#86)C\n`\nend", "abc", 3), "end without a newline", 0);
    check(decodes_to("begin-base64 644 x\nYW\nJj\n====\n", "abc", 3), "base64 split across lines", 0);
    check(decodes_to("begin-base64 644 x\nYQ==\n====\n", "a", 1), "base64 padding", 0);
    check(refused("no file here\n", "no begin line"), "no begin line", 0);
    check(refused("begin 644 x\n#86)C\n", "no end line"), "no end line", 0);
    check(refused("begin-base64 644 x\nYWJj\n", "no end line"), "no base64 end line", 0);
    check(refused("begin 644 x\n#86)~\n`\nend\n", "bad character"), "bad character", 0);
    check(refused("begin-base64 644 x\nYW*j\n====\n", "bad character"), "bad base64 character", 0);
    /* Lines that only look like begin lines are skipped. */
    check(refused("begin 644\n`\nend\n", "no begin line"), "begin without a name", 0);
    check(refused("begin 9x4 f\n`\nend\n", "no begin line"), "bad mode", 0);
    {
        /* "end" and a NUL is not the end line (the fuzzer read past "end" here). */
        static const char text[] = "begin 644 x\nend\0x\n`\nend\n";
        check(!decode(&d, text, sizeof(text) - 1, 4) && d.error && !strcmp(d.error, "bad character"), "end and NUL", 0);
    }
    {
        /* A body line over 512 characters. */
        static char text[1024] = "begin 644 x\n";
        memset(text + strlen(text), 'M', 600);
        strcat(text, "\n`\nend\n");
        check(refused(text, "line too long"), "long line", 0);
    }
    if (failed) {
        printf("%u of %u uucode cases failed\n", failed, total);
        return 1;
    }
    printf("PASS: %u uucode cases (%u binascii vectors, round trips, headers, errors).\n", total, vectors);
    return 0;
}
