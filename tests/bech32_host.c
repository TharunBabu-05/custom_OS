/* bech32 (task 696): the BIP-173 and BIP-350 test vectors, Bitcoin Core's
 * base58_encode_decode.json, and Base58Check values from Python hashlib. */
#include "bech32.h"
#include <ctype.h>
#include <stdio.h>
#include <string.h>

static unsigned failed, total;
static void check(bool ok, const char *what, const char *input)
{
    ++total;
    if (!ok) {
        printf("FAIL %s: %s\n", what, input);
        ++failed;
    }
}
static void lower(char *out, const char *in)
{
    size_t i = 0;
    for (; in[i]; ++i) { out[i] = (char)tolower((unsigned char)in[i]); }
    out[i] = 0;
}
static size_t unhex(uint8_t *out, const char *hex)
{
    size_t n = 0;
    for (; hex[0] && hex[1]; hex += 2) {
        unsigned v;
        sscanf(hex, "%2x", &v);
        out[n++] = (uint8_t)v;
    }
    return n;
}
static void tohex(char *out, const uint8_t *data, size_t n)
{
    for (size_t i = 0; i < n; ++i) { sprintf(out + 2 * i, "%02x", data[i]); }
    out[2 * n] = 0;
}

/* A valid string decodes with its encoding and encodes back to itself. */
static void valid(const char *text, enum bech32_encoding want)
{
    char hrp[BECH32_HRP_MAX + 1], again[BECH32_MAX + 1], low[BECH32_MAX + 8];
    uint8_t values[BECH32_VALUES_MAX];
    size_t count = 0;
    enum bech32_encoding got = bech32_decode(text, strlen(text), hrp, values, &count);
    check(got == want, "valid string", text);
    lower(low, text);
    check(
        got == want && bech32_encode(again, sizeof(again), hrp, values, count, want) && !strcmp(again, low),
        "re-encode", text);
    /* Any single changed character breaks the checksum. */
    char broken[BECH32_MAX + 8];
    strcpy(broken, low);
    size_t at = strlen(broken) - 1;
    broken[at] = broken[at] == 'q' ? 'p' : 'q';
    check(bech32_decode(broken, strlen(broken), hrp, values, &count) == BECH32_NONE, "changed character", text);
}
static void invalid(const char *text, size_t length)
{
    char hrp[BECH32_HRP_MAX + 1];
    uint8_t values[BECH32_VALUES_MAX];
    size_t count;
    check(bech32_decode(text, length, hrp, values, &count) == BECH32_NONE, "invalid string", text);
}
static void address(const char *text, const char *script)
{
    uint8_t program[40], want[64];
    size_t length = 0, want_bytes = unhex(want, script);
    unsigned version = 99;
    const char *hrp = tolower((unsigned char)text[0]) == 'b' ? "bc" : "tb";
    bool ok = segwit_decode(&version, program, &length, hrp, text);
    check(
        ok && want_bytes == length + 2 && want[0] == (version ? version + 0x50 : 0) && want[1] == length &&
            !memcmp(want + 2, program, length),
        "segwit address", text);
    char again[BECH32_MAX + 1], low[BECH32_MAX + 8];
    lower(low, text);
    check(
        ok && segwit_encode(again, sizeof(again), hrp, version, program, length) && !strcmp(again, low),
        "segwit re-encode", text);
    check(!segwit_decode(&version, program, &length, hrp[0] == 'b' ? "tb" : "bc", text), "wrong HRP", text);
}
static void bad_address(const char *text)
{
    uint8_t program[40];
    size_t length;
    unsigned version;
    check(
        !segwit_decode(&version, program, &length, "bc", text) &&
            !segwit_decode(&version, program, &length, "tb", text),
        "invalid segwit address", text);
}
static void base58(const char *hex, const char *text)
{
    uint8_t data[BASE58_MAX], back[BASE58_MAX];
    char out[512];
    size_t n = unhex(data, hex), m = 0;
    check(base58_encode(out, sizeof(out), data, n) && !strcmp(out, text), "base58 encode", text);
    check(
        base58_decode(back, &m, sizeof(back), text, strlen(text)) && m == n && !memcmp(back, data, n), "base58 decode",
        text);
}
static void base58check(const char *hex, const char *text)
{
    uint8_t data[BASE58_MAX], back[BASE58_MAX + 4];
    char out[512], hex_back[2 * BASE58_MAX + 1];
    size_t n = unhex(data, hex), m = 0;
    check(base58check_encode(out, sizeof(out), data, n) && !strcmp(out, text), "base58check encode", text);
    bool ok = base58check_decode(back, &m, sizeof(back), text, strlen(text));
    if (ok) { tohex(hex_back, back, m); }
    check(ok && !strcmp(hex_back, hex), "base58check decode", text);
    /* A changed character fails the checksum. */
    char broken[512];
    strcpy(broken, text);
    broken[strlen(broken) / 2] ^= broken[strlen(broken) / 2] == 'z' ? 1 : 3;
    check(!base58check_decode(back, &m, sizeof(back), broken, strlen(broken)), "base58check changed", text);
}

int main(void)
{
    /* BIP-173 valid Bech32 and BIP-350 valid Bech32m strings. */
    static const char *const bech32_ok[] = {
        "A12UEL5L",
        "a12uel5l",
        "an83characterlonghumanreadablepartthatcontainsthenumber1andtheexcludedcharactersbio1tt5tgs",
        "abcdef1qpzry9x8gf2tvdw0s3jn54khce6mua7lmqqqxw",
        "11qqqqqqqqqqqqqqqqqqqqqqqqqqqqqqqqqqqqqqqqqqqqqqqqqqqqqqqqqqqqqqqqqqqqqqqqqqqqqqqqqqc8247j",
        "split1checkupstagehandshakeupstreamerranterredcaperred2y9e3w",
        "?1ezyfcl",
    };
    static const char *const bech32m_ok[] = {
        "A1LQFN3A",
        "a1lqfn3a",
        "an83characterlonghumanreadablepartthatcontainsthetheexcludedcharactersbioandnumber11sg7hg6",
        "abcdef1l7aum6echk45nj3s0wdvt2fg8x9yrzpqzd3ryx",
        "11llllllllllllllllllllllllllllllllllllllllllllllllllllllllllllllllllllllllllllllllllludsr8",
        "split1checkupstagehandshakeupstreamerranterredcaperredlc445v",
        "?1v759aa",
    };
    for (size_t i = 0; i < sizeof(bech32_ok) / sizeof(*bech32_ok); ++i) { valid(bech32_ok[i], BECH32_BECH32); }
    for (size_t i = 0; i < sizeof(bech32m_ok) / sizeof(*bech32m_ok); ++i) { valid(bech32m_ok[i], BECH32_BECH32M); }
    /* The invalid strings of both BIPs; \x20, \x7f and \x80 are the HRP characters out of range. */
    static const char *const bad[] = {
        "\x20"
        "1nwldj5",
        "\x7f"
        "1axkwrx",
        "\x80"
        "1eym55h",
        "an84characterslonghumanreadablepartthatcontainsthenumber1andtheexcludedcharactersbio1569pvx",
        "pzry9x0s0muk",
        "1pzry9x0s0muk",
        "x1b4n0q5v",
        "li1dgmt3",
        "de1lg7wt\xff",
        "A1G7SGD8",
        "10a06t8",
        "1qzzfhee",
        "\x20"
        "1xj0phk",
        "\x7f"
        "1g6xzxy",
        "\x80"
        "1vctc34",
        "an84characterslonghumanreadablepartthatcontainsthetheexcludedcharactersbioandnumber11d6pts4",
        "qyrz8wqd2c9m",
        "1qyrz8wqd2c9m",
        "y1b0jsk6g",
        "lt1igcx5c0",
        "in1muywd",
        "mm1crxm3i",
        "au1s5cgom",
        "M1VUXWEZ",
        "16plkw9",
        "1p2gdwpf",
    };
    for (size_t i = 0; i < sizeof(bad) / sizeof(*bad); ++i) { invalid(bad[i], strlen(bad[i])); }
    invalid("a12uel5l\0", 9); /* a NUL inside the text */
    /* BIP-350's valid segwit addresses (a superset of BIP-173's version 0 ones). */
    address("BC1QW508D6QEJXTDG4Y5R3ZARVARY0C5XW7KV8F3T4", "0014751e76e8199196d454941c45d1b3a323f1433bd6");
    address(
        "tb1qrp33g0q5c5txsp9arysrx4k6zdkfs4nce4xj0gdcccefvpysxf3q0sl5k7",
        "00201863143c14c5166804bd19203356da136c985678cd4d27a1b8c6329604903262");
    address(
        "bc1pw508d6qejxtdg4y5r3zarvary0c5xw7kw508d6qejxtdg4y5r3zarvary0c5xw7kt5nd6y",
        "5128751e76e8199196d454941c45d1b3a323f1433bd6751e76e8199196d454941c45d1b3a323f1433bd6");
    address("BC1SW50QGDZ25J", "6002751e");
    address("bc1zw508d6qejxtdg4y5r3zarvaryvaxxpcs", "5210751e76e8199196d454941c45d1b3a323");
    address(
        "tb1qqqqqp399et2xygdj5xreqhjjvcmzhxw4aywxecjdzew6hylgvsesrxh6hy",
        "0020000000c4a5cad46221b2a187905e5266362b99d5e91c6ce24d165dab93e86433");
    address(
        "tb1pqqqqp399et2xygdj5xreqhjjvcmzhxw4aywxecjdzew6hylgvsesf3hn0c",
        "5120000000c4a5cad46221b2a187905e5266362b99d5e91c6ce24d165dab93e86433");
    address(
        "bc1p0xlxvlhemja6c4dqv22uapctqupfhlxm9h8z3k2e72q4k9hcz7vqzk5jj0",
        "512079be667ef9dcbbac55a06295ce870b07029bfcdb2dce28d959f2815b16f81798");
    /* Invalid segwit addresses of BIP-173 and BIP-350. BIP-173's version 1+
     * addresses used Bech32 and are invalid since BIP-350. */
    static const char *const bad_addresses[] = {
        "tc1qw508d6qejxtdg4y5r3zarvary0c5xw7kg3g4ty",
        "bc1qw508d6qejxtdg4y5r3zarvary0c5xw7kv8f3t5",
        "BC13W508D6QEJXTDG4Y5R3ZARVARY0C5XW7KN40WF2",
        "bc1rw5uspcuh",
        "bc10w508d6qejxtdg4y5r3zarvary0c5xw7kw508d6qejxtdg4y5r3zarvary0c5xw7kw5rljs90",
        "BC1QR508D6QEJXTDG4Y5R3ZARVARYV98GJ9P",
        "tb1qrp33g0q5c5txsp9arysrx4k6zdkfs4nce4xj0gdcccefvpysxf3q0sL5k7",
        "bc1zw508d6qejxtdg4y5r3zarvaryvqyzf3du",
        "tb1qrp33g0q5c5txsp9arysrx4k6zdkfs4nce4xj0gdcccefvpysxf3pjxtptv",
        "bc1gmk9yu",
        "bc1pw508d6qejxtdg4y5r3zarvary0c5xw7kw508d6qejxtdg4y5r3zarvary0c5xw7k7grplx",
        "BC1SW50QA3JX3S",
        "bc1zw508d6qejxtdg4y5r3zarvaryvg6kdaj",
        "tc1p0xlxvlhemja6c4dqv22uapctqupfhlxm9h8z3k2e72q4k9hcz7vq5zuyut",
        "bc1p0xlxvlhemja6c4dqv22uapctqupfhlxm9h8z3k2e72q4k9hcz7vqh2y7hd",
        "tb1z0xlxvlhemja6c4dqv22uapctqupfhlxm9h8z3k2e72q4k9hcz7vqglt7rf",
        "BC1S0XLXVLHEMJA6C4DQV22UAPCTQUPFHLXM9H8Z3K2E72Q4K9HCZ7VQ54WELL",
        "bc1qw508d6qejxtdg4y5r3zarvary0c5xw7kemeawh",
        "tb1q0xlxvlhemja6c4dqv22uapctqupfhlxm9h8z3k2e72q4k9hcz7vq24jc47",
        "bc1p38j9r5y49hruaue7wxjce0updqjuyyx0kh56v8s25huc6995vvpql3jow4",
        "BC130XLXVLHEMJA6C4DQV22UAPCTQUPFHLXM9H8Z3K2E72Q4K9HCZ7VQ7ZWS8R",
        "bc1pw5dgrnzv",
        "bc1p0xlxvlhemja6c4dqv22uapctqupfhlxm9h8z3k2e72q4k9hcz7v8n0nx0muaewav253zgeav",
        "tb1p0xlxvlhemja6c4dqv22uapctqupfhlxm9h8z3k2e72q4k9hcz7vq47Zagq",
        "bc1p0xlxvlhemja6c4dqv22uapctqupfhlxm9h8z3k2e72q4k9hcz7v07qwwzcrf",
        "tb1p0xlxvlhemja6c4dqv22uapctqupfhlxm9h8z3k2e72q4k9hcz7vpggkg4j",
    };
    for (size_t i = 0; i < sizeof(bad_addresses) / sizeof(*bad_addresses); ++i) { bad_address(bad_addresses[i]); }
    /* Encoding refuses what decoding refuses. */
    {
        char out[BECH32_MAX + 1];
        uint8_t values[BECH32_VALUES_MAX + 1] = {0}, program[41] = {0};
        check(!bech32_encode(out, sizeof(out), "", values, 1, BECH32_BECH32), "empty HRP encode", "");
        check(!bech32_encode(out, sizeof(out), "a", values, BECH32_VALUES_MAX + 1, BECH32_BECH32), "long encode", "");
        values[0] = 32;
        check(!bech32_encode(out, sizeof(out), "a", values, 1, BECH32_BECH32), "value 32 encode", "");
        check(!bech32_encode(out, 8, "a", values + 1, 1, BECH32_BECH32), "small buffer encode", "");
        check(!segwit_encode(out, sizeof(out), "bc", 0, program, 21), "version 0 length 21", "");
        check(!segwit_encode(out, sizeof(out), "bc", 17, program, 20), "version 17", "");
        check(!segwit_encode(out, sizeof(out), "bc", 1, program, 41), "program 41 bytes", "");
    }
    /* 8-to-5 and back. */
    {
        uint8_t bytes[] = {0x75, 0x1e, 0x76, 0xe8, 0x19}, five[16], back[16];
        size_t n5 = 0, n8 = 0;
        check(
            bech32_convert_bits(five, &n5, sizeof(five), 5, bytes, 5, 8, true) && n5 == 8 && five[0] == 14 &&
                five[7] == 25 && bech32_convert_bits(back, &n8, sizeof(back), 8, five, n5, 5, false) && n8 == 5 &&
                !memcmp(back, bytes, 5),
            "convert bits", "751e76e819");
    }
    /* Bitcoin Core src/test/data/base58_encode_decode.json. */
    static const char *const b58[][2] = {
        {"", ""},
        {"61", "2g"},
        {"626262", "a3gV"},
        {"636363", "aPEr"},
        {"73696d706c792061206c6f6e6720737472696e67", "2cFupjhnEsSn59qHXstmK2ffpLv2"},
        {"00eb15231dfceb60925886b67d065299925915aeb172c06647", "1NS17iag9jJgTHD1VXjvLCEnZuQ3rJDE9L"},
        {"516b6fcd0f", "ABnLTmg"},
        {"bf4f89001e670274dd", "3SEo3LWLoPntC"},
        {"572e4794", "3EFU7m"},
        {"ecac89cad93923c02321", "EJDM8drfXA6uyA"},
        {"10c8511e", "Rt5zm"},
        {"00000000000000000000", "1111111111"},
        {"00000000000000000000000000000000000000000000000000000000000000000000000000000000",
         "1111111111111111111111111111111111111111"},
        {"00000000000000000000000000000000000000000000000000000000000000000000000000000001",
         "1111111111111111111111111111111111111112"},
        {"0000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000"
         "000000000000000000000000000000000000000000000000000000000000ec39d04c37e71e5d591881f6",
         "111111111111111111111111111111111111111111111111111111111111111111111111111111111111115TYzLYH1udmLdzCLM"},
        {"000111d38e5fc9071ffcd20b4a763cc9ae4f252bb4e48fd66a835e252ada93ff480d6dd43dc62a641155a5",
         "123456789ABCDEFGHJKLMNPQRSTUVWXYZabcdefghijkmnopqrstuvwxyz"},
        {"000102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f202122232425262728292a2b2c2d2e2f3031323334353637"
         "38393a3b3c3d3e3f404142434445464748494a4b4c4d4e4f505152535455565758595a5b5c5d5e5f606162636465666768696a6b6c6d6e"
         "6f707172737475767778797a7b7c7d7e7f808182838485868788898a8b8c8d8e8f909192939495969798999a9b9c9d9e9fa0a1a2a3a4a5"
         "a6a7a8a9aaabacadaeafb0b1b2b3b4b5b6b7b8b9babbbcbdbebfc0c1c2c3c4c5c6c7c8c9cacbcccdcecfd0d1d2d3d4d5d6d7d8d9dadbdc"
         "dddedfe0e1e2e3e4e5e6e7e8e9eaebecedeeeff0f1f2f3f4f5f6f7f8f9fafbfcfdfeff",
         "1cWB5HCBdLjAuqGGReWE3R3CguuwSjw6RHn39s2yuDRTS5NsBgNiFpWgAnEx6VQi8csexkgYw3mdYrMHr8x9i7aEwP8kZ7vccXWqKDvGv3u1Gx"
         "FKPuAkn8JCPPGDMf3vMMnbzm6Nh9zh1gcNsMvH3ZNLmP5fSG6DGbbi2tuwMWPthr4boWwCxf7ewSgNQeacyozhKDDQQ1qL5fQFUW52QKUZDZ5"
         "fw3KXNQJMcNTcaB723LchjeKun7MuGW5qyCBZYzA1KjofN1gYBV3NqyhQJ3Ns746GNuf9N2pQPmHz4xpnSrrfCvy6TVVz5d4PdrjeshsWQwpZ"
         "sZGzvbdAdN8MKV5QsBDY"},
        {"271f359e", "zzzzy"},
        {"271f359f", "zzzzz"},
        {"271f35a0", "211111"},
        {"271f35a1", "211112"},
    };
    for (size_t i = 0; i < sizeof(b58) / sizeof(*b58); ++i) { base58(b58[i][0], b58[i][1]); }
    {
        uint8_t out[64];
        size_t n;
        check(!base58_decode(out, &n, sizeof(out), "3EFU0m", 6), "base58 zero digit", "3EFU0m");
        check(!base58_decode(out, &n, sizeof(out), "3EFUOm", 6), "base58 letter O", "3EFUOm");
        check(!base58_decode(out, &n, sizeof(out), "3EFUIm", 6), "base58 letter I", "3EFUIm");
        check(!base58_decode(out, &n, sizeof(out), "3EFUlm", 6), "base58 letter l", "3EFUlm");
        check(!base58_decode(out, &n, 3, "3EFU7m", 6), "base58 small buffer", "3EFU7m");
    }
    /* Base58Check values computed with Python hashlib (the genesis block
     * address and the Bitcoin wiki's WIF key among them). */
    base58check("0062e907b15cbf27d5425399ebf6f0fb50ebb88f18", "1A1zP1eP5QGefi2DMPTfTL5SLmv7DivfNa");
    base58check("00eb15231dfceb60925886b67d065299925915aeb1", "1NS17iag9jJgTHD1VXjvLCEnZuQ3rJED9L");
    base58check(
        "800c28fca386c7a227600b2fe50b7cae11ec86d3bf1fbe471be89827e19d72aa1d",
        "5HueCGU8rMjxEXxiPuD5BDku4MkFqeZyd4dZ1jvhTVqvbTLvyTJ");
    base58check("", "3QJmnh");
    base58check("00", "1Wh4bh");
    base58check("0000ff", "11VmypLhv");
    base58check("051111111111111111111111111111111111111111", "33FFrcn4Tv1qgGEuXPkkPdr44DuWp3RzPo");
    {
        uint8_t out[64];
        size_t n;
        check(!base58check_decode(out, &n, sizeof(out), "zzz", 3), "base58check too short", "zzz");
    }
    if (failed) {
        printf("%u of %u bech32 cases failed\n", failed, total);
        return 1;
    }
    printf("PASS: %u bech32 cases (BIP-173/350 strings and addresses, Base58, Base58Check).\n", total);
    return 0;
}
