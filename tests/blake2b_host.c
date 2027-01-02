/* BLAKE2b (task 677): the RFC 7693 appendix A vector and values from
 * Python's hashlib.blake2b (unkeyed and keyed, several lengths). */
#include "blake2b.h"
#include <stdio.h>
#include <string.h>

static unsigned failed, total;
static void check(const char *name, const uint8_t *digest, size_t n, const char *hex)
{
    char got[129];
    for (size_t i = 0; i < n; ++i) { snprintf(got + 2 * i, 3, "%02x", digest[i]); }
    ++total;
    if (strcmp(got, hex)) {
        printf("FAIL %s: %s\n", name, got);
        ++failed;
    }
}

int main(void)
{
    uint8_t d[64];
    blake2b(d, 64, NULL, 0, "abc", 3);
    check(
        "RFC 7693 abc", d, 64,
        "ba80a53f981c4d0d6a2797b69f12f6e94c212f14685ac4b74b12bb6fdbffa2d17d87c5392aab792dc252d5de4533cc9518d38aa8dbf1925ab92386edd4009923");
    blake2b(d, 64, NULL, 0, "", 0);
    check(
        "empty", d, 64,
        "786a02f742015903c6c6fd852552d272912f4740e15847618a86e217f71f5419d25e1031afee585313896444934eb04b903a685b1448b755d56f701afe9be2ce");
    blake2b(d, 32, NULL, 0, "abc", 3);
    check("256 bits", d, 32, "bddd813c634239723171ef3fee98579b94964e3bb1cb3e427262c8c068d52319");
    const char *fox = "The quick brown fox jumps over the lazy dog";
    blake2b(d, 64, "key", 3, fox, strlen(fox));
    check(
        "keyed", d, 64,
        "66f642208454bf2e066dac9eab68fae0146bb544c1d46e1f427008f068a45d872cd0c1fc23e7ba82a95d084aadf5e4af9edaf761fb6ced9e485a28c59a3f714c");
    static uint8_t data[1024];
    for (int i = 0; i < 1024; ++i) { data[i] = (uint8_t)i; }
    /* Fed in uneven pieces across block boundaries. */
    struct blake2b s;
    blake2b_init(&s, 20, "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef", 64);
    for (size_t at = 0, step = 1; at < sizeof(data); at += step, step = step * 3 % 257 + 1) {
        blake2b_update(&s, data + at, at + step <= sizeof(data) ? step : sizeof(data) - at);
    }
    blake2b_final(&s, d);
    check("64-byte key, 160 bits, pieces", d, 20, "89e88085d2c6ca1a8042f50e3e51577cd0a9744b");
    static const uint8_t zeros[128];
    blake2b(d, 64, NULL, 0, zeros, 128);
    check(
        "exactly one block", d, 64,
        "865939e120e6805438478841afb739ae4250cf372653078a065cdcfffca4caf798e6d462b65d658fc165782640eded70963449ae1500fb0f24981d7727e22c41");
    if (failed) {
        printf("%u of %u cases failed\n", failed, total);
        return 1;
    }
    printf("PASS: %u BLAKE2b cases (RFC 7693 vector, Python hashlib values, keys, lengths, pieces).\n", total);
    return 0;
}
