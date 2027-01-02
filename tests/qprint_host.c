/* qprint (task 698): quoted-printable encoding and decoding checked against
 * Python's quopri (scripts/qprint-vectors.py), fed in pieces of every size. */
#include "qprint.h"
#include <stdio.h>
#include <string.h>

static char output[65536];
static size_t used;
static bool collect(void *context, const char *data, size_t bytes)
{
    (void)context;
    if (bytes > sizeof(output) - used) { return false; }
    memcpy(output + used, data, bytes);
    used += bytes;
    return true;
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
static void show(const char *label, const char *data, size_t bytes)
{
    printf("  %s: ", label);
    for (size_t i = 0; i < bytes; ++i) {
        unsigned char c = (unsigned char)data[i];
        printf(c >= 32 && c < 127 && c != '\\' ? "%c" : "\\x%02x", c);
    }
    printf("\n");
}

int main(int argc, char **argv)
{
    if (argc != 2) { return 2; }
    FILE *file = fopen(argv[1], "r");
    if (!file) { return 2; }
    static char line[100000], source[20000], expected[40000];
    static struct qp_encoder encoder;
    static struct qp_decoder decoder;
    unsigned number = 0, failed = 0, total = 0, encodings = 0, decodings = 0;
    static const size_t pieces[] = {1, 2, 3, 7, 76, 4096, 65536};
    while (fgets(line, sizeof(line), file)) {
        ++number;
        char kind = line[0], flags[8];
        char *first = line + 2 + strcspn(line + 2, " ") + 1, *second = strchr(first, ' ');
        if (!second || sscanf(line + 2, "%7s", flags) != 1) { return 2; }
        *second++ = 0;
        second[strcspn(second, "\n")] = 0;
        size_t source_bytes = unhex(source, first), expected_bytes = unhex(expected, second);
        bool quotetabs = strchr(flags, 't'), header = strchr(flags, 'h'), binary = strchr(flags, 'b');
        kind == 'E' ? ++encodings : ++decodings;
        for (size_t p = 0; p < sizeof(pieces) / sizeof(*pieces); ++p) {
            size_t piece = pieces[p];
            bool ok = true;
            used = 0;
            if (kind == 'E') { qp_encode_init(&encoder, quotetabs, binary, header); }
            if (kind == 'D') { qp_decode_init(&decoder, header); }
            for (size_t at = 0; ok && at < source_bytes; at += piece) {
                size_t n = source_bytes - at < piece ? source_bytes - at : piece;
                ok = kind == 'E' ? qp_encode_feed(&encoder, (const unsigned char *)source + at, n, collect, NULL)
                                 : qp_decode_feed(&decoder, source + at, n, collect, NULL);
            }
            ok = ok && (kind == 'E' ? qp_encode_end(&encoder, collect, NULL) : qp_decode_end(&decoder, collect, NULL));
            ++total;
            if (!ok || used != expected_bytes || memcmp(output, expected, used)) {
                printf("FAIL line %u (%c %s, pieces of %zu)\n", number, kind, flags, piece);
                show("input", source, source_bytes);
                show("want", expected, expected_bytes);
                show("got", output, used);
                ++failed;
                break;
            }
        }
    }
    fclose(file);
    if (failed) {
        printf("%u of %u qprint cases failed\n", failed, total);
        return 1;
    }
    printf(
        "PASS: %u qprint cases (%u quopri encodings and %u decodings, in 7 piece sizes).\n", total, encodings,
        decodings);
    return 0;
}
