/* Host tests for P-256 ECDSA signing: RFC 6979 A.2.5 known answers,
 * hedged nonces, verification and rejection of malformed inputs. */
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "ecdsa.h"
#include "p256.h"
#include "sha256.h"

static void hex(const char *text, unsigned char *out, size_t bytes)
{
    for (size_t i = 0; i < bytes; ++i) {
        unsigned value = 0;
        assert(sscanf(text + 2 * i, "%2x", &value) == 1);
        out[i] = (unsigned char)value;
    }
}

static void digest(const char *message, unsigned char out[32])
{
    struct sha256 hash;
    sha256_init(&hash);
    sha256_update(&hash, message, strlen(message));
    sha256_final(&hash, out);
}

/* RFC 6979 A.2.5: P-256 key pair. */
static const char private_hex[] = "C9AFA9D845BA75166B5C215767B1D6934E50C3DB36E89B127B8A622B120F6721";
static const char public_hex[] = "60FED4BA255A9D31C961EB74C6356D68C049B8923B61FA6CE669622E60F29FB6"
                                 "7903FE1008B8BC99A41AE9E95628BC64F2F1B20C2D7E9F5177A3C294D4462299";

struct vector {
    const char *message, *k, *r, *s;
};
static const struct vector vectors[] = {
    {"sample", "A6E3C57DD01ABE90086538398355DD4C3B17AA873382B0F24D6129493D8AAD60",
     "EFD48B2AACB6A8FD1140DD9CD45E81D69D2C877B56AAF991C34D0EA84EAF3716",
     "F7CB1C942D657C41D436C7A1B6E29F65F3E900DBB9AFF4064DC4AB2F843ACDA8"},
    {"test", "D16B6AE827F17175E040871A1C7EC3500192C4C92677336EC2537ACAEE0008E0",
     "F1ABB023518351CD71D881567B1EA663ED3EFCF6C5132B354F28D3B0B7D38367",
     "019F4113742A2B14BD25926B49C649155F267E60D3814B4C0CC84250E46F0083"},
};

static void sign_parts(
    const unsigned char key[32], const unsigned char *entropy, const unsigned char hash[32], unsigned char r[32],
    unsigned char s[32])
{
    unsigned char der[72];
    size_t bytes = ecdsa_p256_sign(key, entropy, hash, der);
    assert(bytes > 8 && bytes <= 72);
    assert(ecdsa_p256_decode_der(der, bytes, r, s));
}

int main(void)
{
    unsigned char key[32], public_key[64], derived[64], hash[32], r[32], s[32];
    hex(private_hex, key, 32);
    hex(public_hex, public_key, 64);
    p256_generator(derived);
    assert(p256_multiply(key, derived, derived) && !memcmp(derived, public_key, 64));

    for (size_t i = 0; i < sizeof(vectors) / sizeof(vectors[0]); ++i) {
        unsigned char k[32], expect_k[32], expect_r[32], expect_s[32];
        hex(vectors[i].k, expect_k, 32);
        hex(vectors[i].r, expect_r, 32);
        hex(vectors[i].s, expect_s, 32);
        digest(vectors[i].message, hash);
        assert(ecdsa_p256_nonce(key, hash, NULL, 0, k) && !memcmp(k, expect_k, 32));
        sign_parts(key, NULL, hash, r, s);
        assert(!memcmp(r, expect_r, 32) && !memcmp(s, expect_s, 32));
        assert(ecdsa_p256_verify(public_key, hash, r, s));
        s[31] ^= 1;
        assert(!ecdsa_p256_verify(public_key, hash, r, s));
    }

    /* Hedged nonces: same entropy is reproducible, different entropy
     * changes the nonce, and every result still verifies. */
    digest("sample", hash);
    unsigned char entropy[32], r1[32], s1[32], r2[32], s2[32], k1[32], k2[32], plain[32];
    for (unsigned i = 0; i < 32; ++i) { entropy[i] = (unsigned char)(i * 7 + 3); }
    sign_parts(key, entropy, hash, r1, s1);
    sign_parts(key, entropy, hash, r2, s2);
    assert(!memcmp(r1, r2, 32) && !memcmp(s1, s2, 32));
    assert(ecdsa_p256_verify(public_key, hash, r1, s1));
    entropy[0] ^= 0x80;
    sign_parts(key, entropy, hash, r2, s2);
    assert(memcmp(r1, r2, 32) && ecdsa_p256_verify(public_key, hash, r2, s2));
    assert(ecdsa_p256_nonce(key, hash, entropy, 32, k1) && ecdsa_p256_nonce(key, hash, NULL, 0, plain));
    assert(memcmp(k1, plain, 32));
    /* One repeated entropy value must still give distinct nonces for two
     * messages, which is what protects the key if the RNG repeats itself. */
    unsigned char other[32];
    digest("test", other);
    assert(ecdsa_p256_nonce(key, other, entropy, 32, k2) && memcmp(k1, k2, 32));

    /* Invalid keys and arguments produce no signature. */
    unsigned char der[72], zero[32] = {0}, order[32];
    hex("FFFFFFFF00000000FFFFFFFFFFFFFFFFBCE6FAADA7179E84F3B9CAC2FC632551", order, 32);
    assert(!ecdsa_p256_sign(zero, NULL, hash, der));
    assert(!ecdsa_p256_sign(order, NULL, hash, der));
    assert(!ecdsa_p256_sign(key, NULL, NULL, der));
    assert(!ecdsa_p256_nonce(key, hash, entropy, 65, k1));
    for (unsigned i = 0; i < 32; ++i) { assert(!k1[i]); }

    /* Signatures over a hash that is not reduced modulo n still verify. */
    unsigned char high[32];
    memset(high, 0xff, sizeof(high));
    sign_parts(key, NULL, high, r, s);
    assert(ecdsa_p256_verify(public_key, high, r, s));

    puts("ECDSA host tests passed: RFC 6979 A.2.5, hedged nonces, verification and rejection.");
    return 0;
}
