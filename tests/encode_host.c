/* base64 and base32 (the RFC 4648 section 10 vectors), od lines (GNU od
 * output) and checksum lines (task 626). */
#include "encode.h"
#include <stdio.h>
#include <string.h>

static char output[1024];
static size_t used;
static bool collect(void *context, const char *data, size_t bytes)
{
    (void)context;
    if (bytes > sizeof(output) - 1 - used) { return false; }
    memcpy(output + used, data, bytes);
    used += bytes;
    output[used] = 0;
    return true;
}
static void reset(void)
{
    used = 0;
    output[0] = 0;
}

static unsigned failed, total;
static void expect(const char *name, bool ok, const char *want)
{
    ++total;
    if (!ok || strcmp(output, want)) {
        printf("FAIL %s: expected [%s], got [%s]%s\n", name, want, output, ok ? "" : " (failed)");
        ++failed;
    }
    reset();
}

static bool encode(bool base32, unsigned wrap, const char *text)
{
    struct enc_codec c;
    enc_init(&c, base32, wrap);
    return enc_encode(&c, (const unsigned char *)text, strlen(text), collect, NULL) &&
        enc_encode_end(&c, collect, NULL);
}
/* Returns true when the whole input decoded. */
static bool decode(bool base32, const char *text)
{
    struct enc_codec c;
    enc_init(&c, base32, 0);
    return enc_decode(&c, text, strlen(text), collect, NULL) && enc_decode_end(&c);
}

int main(void)
{
    static const char *const plain[] = {"", "f", "fo", "foo", "foob", "fooba", "foobar"};
    static const char *const b64[] = {"", "Zg==", "Zm8=", "Zm9v", "Zm9vYg==", "Zm9vYmE=", "Zm9vYmFy"};
    static const char *const b32[] = {
        "", "MY======", "MZXQ====", "MZXW6===", "MZXW6YQ=", "MZXW6YTB", "MZXW6YTBOI======"};
    for (unsigned i = 0; i < 7; ++i) {
        expect("base64 encode", encode(false, 0, plain[i]), b64[i]);
        expect("base64 decode", decode(false, b64[i]), plain[i]);
        expect("base32 encode", encode(true, 0, plain[i]), b32[i]);
        expect("base32 decode", decode(true, b32[i]), plain[i]);
    }
    expect("base64 wrap", encode(false, 4, "foobar"), "Zm9v\nYmFy\n");
    expect("base64 wrap 76", encode(false, 76, "f"), "Zg==\n");
    expect("base64 empty wrap", encode(false, 76, ""), "");
    expect("base64 newlines", decode(false, "Zm9v\nYmFy\n"), "foobar");
    expect("base64 binary", decode(false, "/+8A"), "\xff\xef");
    ++total;
    if (decode(false, "Zm9v!")) { printf("FAIL base64 accepted an invalid character\n"), ++failed; }
    reset();
    ++total;
    if (decode(false, "Zg=")) { printf("FAIL base64 accepted a short group\n"), ++failed; }
    reset();
    ++total;
    if (decode(false, "Zg==Zg==")) { printf("FAIL base64 accepted data after padding\n"), ++failed; }
    reset();
    ++total;
    if (decode(true, "MZXW6Y==")) { printf("FAIL base32 accepted two padding characters\n"), ++failed; }
    reset();

    const unsigned char ab[] = {'A', 'B', '\n'}, minus[] = {0xff, 0xff};
    expect("od o2", enc_od_line("o2", 'o', 0, ab, 3, collect, NULL), "0000000 041101 000012\n");
    expect("od x1", enc_od_line("x1", 'o', 0, ab, 3, collect, NULL), "0000000 41 42 0a\n");
    expect("od c", enc_od_line("c", 'o', 0, ab, 3, collect, NULL), "0000000   A   B  \\n\n");
    expect("od d2", enc_od_line("d2", 'o', 0, minus, 2, collect, NULL), "0000000     -1\n");
    expect("od u1", enc_od_line("u1", 'd', 0, ab, 1, collect, NULL), "0000000  65\n");
    expect("od x2", enc_od_line("x2", 'x', 16, ab, 3, collect, NULL), "000010 4241 000a\n");
    expect("od -A n", enc_od_line("x1", 'n', 0, ab, 2, collect, NULL), " 41 42\n");
    expect("od address", enc_od_address('o', 3, collect, NULL), "0000003");
    ++total;
    if (enc_od_valid_type("x3") || enc_od_valid_type("q1") || !enc_od_valid_type("d4") || !enc_od_valid_type("c")) {
        printf("FAIL od type validation\n");
        ++failed;
    }

    char line[200];
    unsigned char digest[64];
    size_t bytes = 0;
    memset(line, 'a', 64);
    strcpy(line + 64, "  file.txt");
    const char *name = enc_check_line(line, digest, &bytes);
    ++total;
    if (!name || strcmp(name, "file.txt") || bytes != 32 || digest[0] != 0xaa) {
        printf("FAIL check line\n");
        ++failed;
    }
    line[65] = '*';
    ++total;
    if (!enc_check_line(line, digest, &bytes)) { printf("FAIL check line binary mark\n"), ++failed; }
    ++total;
    if (enc_check_line("abcd  file", digest, &bytes) || enc_check_line(line + 1, digest, &bytes)) {
        printf("FAIL check line accepted a bad digest\n");
        ++failed;
    }
    if (failed) {
        printf("%u of %u cases failed\n", failed, total);
        return 1;
    }
    printf("PASS: %u base64, base32, od and checksum-line cases.\n", total);
    return 0;
}
