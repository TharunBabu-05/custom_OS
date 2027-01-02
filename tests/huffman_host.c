/* uhuff (task 704): code costs and entropies of known distributions against
 * Python (an optimal code from heapq merges, math.log2), a file whose code
 * is forced byte for byte, the CRC-32 check value, exact round trips fed in
 * uneven pieces, and corrupt files refused. */
#include "huffman.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static unsigned failed, total;
static void check(const char *name, bool ok)
{
    ++total;
    if (!ok) {
        printf("FAIL %s\n", name);
        ++failed;
    }
}

static const char TEXT[] =
    "It was a bright cold day in spring, and the clocks were striking nine. Pack my box with five dozen "
    "liquor jugs! How vexingly quick daft zebras jump; the five boxing wizards jump quickly. ";

/* Python: total bytes, the cost in bits of an optimal code, round(H * 2^20). */
static const struct known {
    const char *name;
    uint64_t bytes, cost, entropy;
} known[] = {
    {"dyadic", 16, 30, 1966080}, /* H = 1.875000, L = 1.875000 */
    {"two symbols 9:1", 10000, 10000, 491778}, /* H = 0.468996, L = 1.000000 */
    {"uniform 256", 1792, 14336, 8388608}, /* H = 8.000000, L = 8.000000 */
    {"one byte", 1000, 1000, 0}, /* H = 0, one bit per byte */
    {"text", 187, 862, 4791098}, /* H = 4.569147, L = 4.609626 */
    {"geometric", 65535, 131053, 2096873}, /* H = 1.999734, L = 1.999741 */
    {"zipf 100", 51834, 277326, 5566095}, /* H = 5.308241, L = 5.350272 */
    {"mixed 256", 12511, 97030, 8102260}, /* H = 7.726917, L = 7.755575 */
    {"fibonacci 26", 317810, 832010, 2633737}, /* H = 2.511728, optimal L = 2.617948 (25 bits deep) */
};

static void counts_of(unsigned which, uint64_t freq[HF_SYMBOLS])
{
    memset(freq, 0, HF_SYMBOLS * sizeof(freq[0]));
    uint64_t a = 1, b = 1;
    for (unsigned k = 0; k < HF_SYMBOLS; ++k) {
        switch (which) {
            case 0: freq[k] = k == 'a' ? 8 : k == 'b' ? 4 : k == 'c' ? 2 : k == 'd' || k == 'e' ? 1 : 0; break;
            case 1: freq[k] = k == 0 ? 9000 : k == 1 ? 1000 : 0; break;
            case 2: freq[k] = 7; break;
            case 3: freq[k] = k == 65 ? 1000 : 0; break;
            case 4: break;
            case 5: freq[k] = k < 16 ? 1u << (15 - k) : 0; break;
            case 6: freq[k] = k < 100 ? 10000 / (k + 1) : 0; break;
            case 7: freq[k] = (k * 37 + 11) % 97 + 1; break;
            default:
                if (k < 26) {
                    freq[k] = a;
                    uint64_t t = a + b;
                    a = b;
                    b = t;
                }
        }
    }
    if (which == 4) { hf_count(freq, TEXT, strlen(TEXT)); }
}

static uint32_t state = 704;
static uint32_t next_random(void)
{
    state ^= state << 13;
    state ^= state >> 17;
    state ^= state << 5;
    return state;
}

/* Bytes with these counts, shuffled. */
static size_t data_of(const uint64_t freq[HF_SYMBOLS], unsigned char *data)
{
    size_t n = 0;
    for (unsigned s = 0; s < HF_SYMBOLS; ++s) {
        for (uint64_t i = 0; i < freq[s]; ++i) { data[n++] = (unsigned char)s; }
    }
    for (size_t i = n; i > 1; --i) {
        size_t j = next_random() % i;
        unsigned char t = data[i - 1];
        data[i - 1] = data[j];
        data[j] = t;
    }
    return n;
}

struct sink {
    unsigned char *data;
    size_t used, capacity;
};
static bool collect(void *context, const void *data, size_t bytes)
{
    struct sink *s = context;
    if (bytes > s->capacity - s->used) { return false; }
    memcpy(s->data + s->used, data, bytes);
    s->used += bytes;
    return true;
}

enum { LIMIT = 1 << 20 };
static unsigned char input[LIMIT], packed[LIMIT + 4096], unpacked[LIMIT];
static struct hf_encoder encoder;
static struct hf_decoder decoder;

/* Compresses in pieces of random sizes; returns the compressed size or 0. */
static size_t compress(const unsigned char *data, size_t bytes, const uint8_t length[HF_SYMBOLS])
{
    struct sink out = {packed, 0, sizeof(packed)};
    if (!hf_encode_begin(&encoder, length, bytes, hf_crc32(0, data, bytes), collect, &out)) { return 0; }
    for (size_t at = 0; at < bytes;) {
        size_t piece = 1 + next_random() % 700;
        if (piece > bytes - at) { piece = bytes - at; }
        if (!hf_encode(&encoder, data + at, piece)) { return 0; }
        at += piece;
    }
    return hf_encode_end(&encoder) ? out.used : 0;
}

static enum hf_status expand(const unsigned char *data, size_t bytes, size_t *out_bytes)
{
    struct sink out = {unpacked, 0, sizeof(unpacked)};
    hf_decode_init(&decoder);
    enum hf_status status = HF_OK;
    for (size_t at = 0; at < bytes && !status;) {
        size_t piece = 1 + next_random() % 300;
        if (piece > bytes - at) { piece = bytes - at; }
        status = hf_decode(&decoder, data + at, piece, collect, &out);
        at += piece;
    }
    if (!status) { status = hf_decode_end(&decoder, collect, &out); }
    *out_bytes = out.used;
    return status;
}

static bool round_trip(const unsigned char *data, size_t bytes)
{
    uint64_t freq[HF_SYMBOLS] = {0};
    uint8_t length[HF_SYMBOLS];
    hf_count(freq, data, bytes);
    hf_lengths(freq, length);
    size_t size = compress(data, bytes, length);
    size_t back;
    return size && size == hf_compressed_size(freq, length) && expand(packed, size, &back) == HF_OK && back == bytes &&
        !memcmp(unpacked, data, bytes);
}

int main(void)
{
    check("CRC-32 check value", hf_crc32(0, "123456789", 9) == 0xcbf43926u);
    check("CRC-32 of the text", hf_crc32(0, TEXT, strlen(TEXT)) == 0x61e0b5f5u);
    check("CRC-32 in pieces", hf_crc32(hf_crc32(0, "1234", 4), "56789", 5) == 0xcbf43926u);

    for (unsigned k = 0; k < sizeof(known) / sizeof(known[0]); ++k) {
        uint64_t freq[HF_SYMBOLS];
        uint8_t length[HF_SYMBOLS];
        counts_of(k, freq);
        hf_lengths(freq, length);
        uint64_t n = 0, longest = 0, used = 0;
        for (unsigned s = 0; s < HF_SYMBOLS; ++s) {
            n += freq[s];
            longest = length[s] > longest ? length[s] : longest;
            used += freq[s] != 0;
            if ((freq[s] != 0) != (length[s] != 0)) { longest = 99; }
        }
        uint64_t bits = hf_code_bits(freq, length), h = hf_entropy_q20(freq);
        char name[96];
        snprintf(name, sizeof(name), "%s: %llu bytes", known[k].name, (unsigned long long)known[k].bytes);
        check(name, n == known[k].bytes && longest <= HF_MAX_BITS);
        bool limited = k == 8;
        snprintf(name, sizeof(name), "%s: %s cost", known[k].name, limited ? "near optimal" : "optimal");
        /* Fibonacci counts make a 25-bit code: halved counts give a slightly longer one, within 1/100 bit. */
        check(name, limited ? bits >= known[k].cost && bits < known[k].cost + n / 100 : bits == known[k].cost);
        snprintf(name, sizeof(name), "%s: entropy", known[k].name);
        check(name, (h > known[k].entropy ? h - known[k].entropy : known[k].entropy - h) <= 16);
        /* The entropy bound: H <= L < H + 1 bits per byte (L = 1 for one byte). */
        uint64_t exact = known[k].entropy;
        bool bound =
            used == 1 ? bits == n : bits * 1048576 + n * 16 >= exact * n && bits * 1048576 < (exact + 1048576) * n;
        snprintf(name, sizeof(name), "%s: within one bit of the entropy", known[k].name);
        check(name, bound);
        printf(
            "%-16s H %.6f  L %.6f  longest %llu\n", known[k].name, (double)h / 1048576, (double)bits / (double)n,
            (unsigned long long)longest);
        size_t bytes = data_of(freq, input);
        snprintf(name, sizeof(name), "%s: round trip", known[k].name);
        check(name, round_trip(input, bytes));
    }

    /* The dyadic file's code is forced (a=0 b=10 c=110 d=1110 e=1111): Python built it byte for byte. */
    static const unsigned char forced[] = {0x55, 0x48, 0x46, 0x31, 0x10, 0x00, 0x00, 0x00, 0x00, 0x00,
                                           0x00, 0x00, 0x6c, 0x51, 0x12, 0x62, 0x04, 0x04, 0x01, 0x01,
                                           0x01, 0x61, 0x62, 0x63, 0x64, 0x65, 0x00, 0xaa, 0xdb, 0xbc};
    const char *dyadic = "aaaaaaaabbbbccde";
    uint64_t freq[HF_SYMBOLS] = {0};
    uint8_t length[HF_SYMBOLS];
    hf_count(freq, dyadic, 16);
    hf_lengths(freq, length);
    size_t size = compress((const unsigned char *)dyadic, 16, length);
    check("forced code bytes", size == sizeof(forced) && !memcmp(packed, forced, size));
    size_t back;
    check(
        "forced code decodes",
        expand(forced, sizeof(forced), &back) == HF_OK && back == 16 && !memcmp(unpacked, dyadic, 16));

    /* Round trips of edge cases and random data. */
    check("empty", round_trip(input, 0));
    memset(freq, 0, sizeof(freq));
    hf_lengths(freq, length);
    check("empty is the fixed header", compress(input, 0, length) == HF_FIXED);
    input[0] = 'x';
    check("one byte", round_trip(input, 1));
    for (unsigned s = 0; s < 256; ++s) { input[s] = (unsigned char)s; }
    check("every byte once", round_trip(input, 256));
    for (unsigned round = 0; round < 60; ++round) {
        size_t bytes = next_random() % 70000;
        unsigned alphabet = 1 + next_random() % 256;
        for (size_t i = 0; i < bytes; ++i) {
            unsigned r = next_random() % alphabet;
            input[i] = (unsigned char)(round & 1 ? r * r % alphabet : r); /* skewed or flat */
        }
        check("random round trip", round_trip(input, bytes));
    }

    /* Corrupt files. */
    memset(freq, 0, sizeof(freq));
    hf_count(freq, TEXT, strlen(TEXT));
    hf_lengths(freq, length);
    size = compress((const unsigned char *)TEXT, strlen(TEXT), length);
    check("text compresses", size > 0 && size < strlen(TEXT));
    static unsigned char copy[4096];
    bool all = true;
    for (size_t cut = 0; cut < size; ++cut) { all = all && expand(packed, cut, &back) != HF_OK; }
    check("every truncation refused", all);
    for (size_t bit = 0; bit < size * 8; ++bit) {
        memcpy(copy, packed, size);
        copy[bit / 8] ^= (unsigned char)(1u << (bit % 8));
        all = all && expand(copy, size, &back) != HF_OK;
    }
    check("every single bit flip refused", all);
    memcpy(copy, packed, size);
    copy[size] = 0;
    check("trailing byte", expand(copy, size + 1, &back) == HF_TRAILING);
    copy[0] = 'X';
    check("bad magic", expand(copy, size, &back) == HF_BAD_MAGIC);
    /* The forced file ends with two padding bits. */
    memcpy(copy, forced, sizeof(forced));
    copy[sizeof(forced) - 1] |= 1;
    check("nonzero padding", expand(copy, sizeof(forced), &back) == HF_BAD_PADDING);
    memcpy(copy, forced, sizeof(forced));
    copy[12] ^= 1;
    check("CRC mismatch", expand(copy, sizeof(forced), &back) == HF_BAD_CRC);
    memcpy(copy, forced, sizeof(forced));
    copy[18] = 2; /* two codes of length 2 as well: over-subscribed */
    check("over-subscribed table", expand(copy, sizeof(forced), &back) == HF_BAD_TABLE);
    memcpy(copy, forced, sizeof(forced));
    copy[16] = 3; /* four bytes only: lengths 1, 2, 3, 4 leave a code free */
    check("incomplete table", expand(copy, sizeof(forced), &back) == HF_BAD_TABLE);
    memcpy(copy, forced, sizeof(forced));
    copy[25] = 'd'; /* d twice */
    check("duplicate byte", expand(copy, sizeof(forced), &back) == HF_BAD_TABLE);
    memcpy(copy, forced, sizeof(forced));
    copy[24] = 'e';
    copy[25] = 'd'; /* not in canonical order within length 4 */
    check("unsorted table", expand(copy, sizeof(forced), &back) == HF_BAD_TABLE);
    memcpy(copy, forced, sizeof(forced));
    copy[17] = 0;
    check("zero longest length", expand(copy, sizeof(forced), &back) == HF_BAD_TABLE);
    copy[17] = HF_MAX_BITS + 1;
    check("too long a length", expand(copy, sizeof(forced), &back) == HF_BAD_TABLE);
    /* A one-byte file has the single code 0, so a 1 bit is not a code. */
    input[0] = input[1] = 'z';
    memset(freq, 0, sizeof(freq));
    hf_count(freq, input, 2);
    hf_lengths(freq, length);
    size = compress(input, 2, length);
    memcpy(copy, packed, size);
    copy[size - 1] = 0x80;
    check("one-byte file", size == HF_FIXED + 3 + 1 && expand(packed, size, &back) == HF_OK && back == 2);
    check("one-byte file, bad code", expand(copy, size, &back) == HF_BAD_CODE);
    /* The encoder refuses a byte without a code, a short input and an incomplete code. */
    memset(length, 0, sizeof(length));
    length['a'] = 1;
    length['b'] = 2;
    struct sink out = {packed, 0, sizeof(packed)};
    check("incomplete code refused", !hf_encode_begin(&encoder, length, 3, 0, collect, &out));
    length['c'] = 2;
    check("complete code accepted", hf_encode_begin(&encoder, length, 3, 0, collect, &out));
    check("byte without a code", !hf_encode(&encoder, "d", 1));
    check("short input", hf_encode(&encoder, "ab", 2) && !hf_encode_end(&encoder));
    check("status text", !strcmp(hf_status_text(HF_BAD_CRC), "CRC mismatch"));

    printf("%u of %u huffman cases passed\n", total - failed, total);
    return failed ? 1 : 0;
}
