/* iconv engine (task 665): byte sequences as Python's codecs produce them. */
#include "charconv.h"
#include <stdio.h>
#include <string.h>

static unsigned char output[256];
static size_t used;
static bool collect(void *context, const void *data, size_t bytes)
{
    (void)context;
    if (bytes > sizeof(output) - used) { return false; }
    memcpy(output + used, data, bytes);
    used += bytes;
    return true;
}

static unsigned failed, total;
/* Converts in pieces of step bytes to exercise split characters. */
static void check(
    const char *name, const char *from, const char *to, bool skip, const void *in, size_t n, const void *want,
    size_t want_bytes, int want_status, unsigned long long want_offset)
{
    for (size_t step = 1; step <= n + 1; step += (step < 4 ? 1 : n)) {
        struct cc_state s;
        cc_init(&s, cc_find(from), cc_find(to), skip);
        used = 0;
        int status = CC_OK;
        for (size_t at = 0; at < n && !status; at += step) {
            status = cc_convert(&s, (const unsigned char *)in + at, at + step <= n ? step : n - at, collect, NULL);
        }
        if (!status) { status = cc_finish(&s); }
        ++total;
        bool ok = status == want_status &&
            (status ? s.offset == want_offset : used == want_bytes && !memcmp(output, want, want_bytes));
        if (!ok) {
            printf(
                "FAIL %s (step %zu): status %d offset %llu, %zu bytes\n", name, step, status,
                (unsigned long long)s.offset, used);
            ++failed;
        }
    }
}

int main(void)
{
    /* "h\u00e9\u20ac\U0001F600" */
    static const unsigned char utf8[] = "h\xc3\xa9\xe2\x82\xac\xf0\x9f\x98\x80";
    static const unsigned char utf16le[] = {'h', 0, 0xe9, 0, 0xac, 0x20, 0x3d, 0xd8, 0x00, 0xde};
    static const unsigned char utf16be[] = {0, 'h', 0, 0xe9, 0x20, 0xac, 0xd8, 0x3d, 0xde, 0x00};
    static const unsigned char utf32be[] = {0, 0, 0, 'h', 0, 0, 0, 0xe9, 0, 0, 0x20, 0xac, 0, 1, 0xf6, 0};
    check("utf8 to utf16le", "UTF-8", "UTF-16LE", false, utf8, 10, utf16le, 10, CC_OK, 0);
    check("utf16le to utf8", "utf-16le", "utf8", false, utf16le, 10, utf8, 10, CC_OK, 0);
    check("utf8 to utf16be", "UTF-8", "UTF-16BE", false, utf8, 10, utf16be, 10, CC_OK, 0);
    check("utf8 to utf32be", "UTF-8", "UTF-32BE", false, utf8, 10, utf32be, 16, CC_OK, 0);
    check("utf32be to utf8", "UTF-32BE", "UTF-8", false, utf32be, 16, utf8, 10, CC_OK, 0);
    check("latin1 to utf8", "ISO-8859-1", "UTF-8", false, "caf\xe9", 4, "caf\xc3\xa9", 5, CC_OK, 0);
    check("utf8 to latin1", "UTF-8", "LATIN1", false, "caf\xc3\xa9", 5, "caf\xe9", 4, CC_OK, 0);
    check("utf8 to ascii unencodable", "UTF-8", "ASCII", false, "ab\xc3\xa9", 4, "", 0, CC_UNENCODABLE, 2);
    check("utf8 to ascii -c", "UTF-8", "ASCII", true, "a\xc3\xa9z", 4, "az", 2, CC_OK, 0);
    check("invalid utf8", "UTF-8", "UTF-16LE", false, "ab\xff", 3, "", 0, CC_INVALID, 2);
    check("overlong", "UTF-8", "UTF-8", false, "\xe0\x80\xaf", 3, "", 0, CC_INVALID, 0);
    check("surrogate in utf8", "UTF-8", "UTF-8", false, "\xed\xa0\x80", 3, "", 0, CC_INVALID, 0);
    check("truncated utf8", "UTF-8", "UTF-16LE", false, "a\xe2\x82", 3, "", 0, CC_INVALID, 1);
    check("lone low surrogate", "UTF-16LE", "UTF-8", false, "\x00\xdc", 2, "", 0, CC_INVALID, 0);
    check("unpaired high surrogate", "UTF-16BE", "UTF-8", false, "\xd8\x00\x00\x41", 4, "", 0, CC_INVALID, 0);
    check("utf32 too large", "UTF-32LE", "UTF-8", false, "\x00\x00\x11\x00", 4, "", 0, CC_INVALID, 0);
    check("ascii high bit", "ASCII", "UTF-8", false, "a\x80", 2, "", 0, CC_INVALID, 1);
    check("invalid -c", "UTF-8", "UTF-8", true, "a\xffz", 3, "az", 2, CC_OK, 0);
    ++total;
    if (cc_find("klingon") != CC_NONE || cc_find("us-ascii") != CC_ASCII) { printf("FAIL names\n"), ++failed; }
    if (failed) {
        printf("%u of %u cases failed\n", failed, total);
        return 1;
    }
    printf("PASS: %u iconv cases (seven encodings, split input, strict decoding, -c).\n", total);
    return 0;
}
