/* HMAC-SHA-256/384/512 and HKDF (task 679): the RFC 4231 and RFC 5869
 * vectors, and values from Python's hmac module (HKDF-SHA-512, keys at and
 * past the block size, the longest output, pieces across blocks). */
#include "hmac.h"
#include <stdio.h>
#include <string.h>

static unsigned failed, total;
static void expect(const char *name, bool ok)
{
    ++total;
    if (!ok) {
        printf("FAIL %s\n", name);
        ++failed;
    }
}
static size_t unhex(const char *hex, uint8_t *out)
{
    size_t n = strlen(hex) / 2;
    for (size_t i = 0; i < n; ++i) {
        unsigned byte;
        sscanf(hex + 2 * i, "%2x", &byte);
        out[i] = (uint8_t)byte;
    }
    return n;
}
static void check(const char *name, const uint8_t *got, size_t n, const char *hex)
{
    char text[2 * 256 + 1];
    for (size_t i = 0; i < n; ++i) { snprintf(text + 2 * i, 3, "%02x", got[i]); }
    text[2 * n] = 0;
    ++total;
    if (strcmp(text, hex)) {
        printf("FAIL %s: %s\n", name, text);
        ++failed;
    }
}

/* RFC 4231 test cases 1-7: key, data, HMAC-SHA-256, -384 and -512 (case 5 keeps 128 bits). */
static const struct rfc4231 {
    const char *key, *data, *mac[3];
} RFC4231[] = {
    {"0b0b0b0b0b0b0b0b0b0b0b0b0b0b0b0b0b0b0b0b",
     "4869205468657265",
     {"b0344c61d8db38535ca8afceaf0bf12b881dc200c9833da726e9376c2e32cff7",
      "afd03944d84895626b0825f4ab46907f15f9dadbe4101ec682aa034c7cebc59cfaea9ea9076ede7f4af152e8b2fa9cb6",
      "87aa7cdea5ef619d4ff0b4241a1d6cb02379f4e2ce4ec2787ad0b30545e17cdedaa833b7d6b8a702038b274eaea3f4e4be9d914eeb61f1702e696c203a126854"}},
    {"4a656665",
     "7768617420646f2079612077616e7420666f72206e6f7468696e673f",
     {"5bdcc146bf60754e6a042426089575c75a003f089d2739839dec58b964ec3843",
      "af45d2e376484031617f78d2b58a6b1b9c7ef464f5a01b47e42ec3736322445e8e2240ca5e69e2c78b3239ecfab21649",
      "164b7a7bfcf819e2e395fbe73b56e0a387bd64222e831fd610270cd7ea2505549758bf75c05a994a6d034f65f8f0e6fdcaeab1a34d4a6b4b636e070a38bce737"}},
    {"aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa",
     "dddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddd",
     {"773ea91e36800e46854db8ebd09181a72959098b3ef8c122d9635514ced565fe",
      "88062608d3e6ad8a0aa2ace014c8a86f0aa635d947ac9febe83ef4e55966144b2a5ab39dc13814b94e3ab6e101a34f27",
      "fa73b0089d56a284efb0f0756c890be9b1b5dbdd8ee81a3655f83e33b2279d39bf3e848279a722c806b485a47e67c807b946a337bee8942674278859e13292fb"}},
    {"0102030405060708090a0b0c0d0e0f10111213141516171819",
     "cdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcd",
     {"82558a389a443c0ea4cc819899f2083a85f0faa3e578f8077a2e3ff46729665b",
      "3e8a69b7783c25851933ab6290af6ca77a9981480850009cc5577c6e1f573b4e6801dd23c4a7d679ccf8a386c674cffb",
      "b0ba465637458c6990e5a8c5f61d4af7e576d97ff94b872de76f8050361ee3dba91ca5c11aa25eb4d679275cc5788063a5f19741120c4f2de2adebeb10a298dd"}},
    {"0c0c0c0c0c0c0c0c0c0c0c0c0c0c0c0c0c0c0c0c",
     "546573742057697468205472756e636174696f6e",
     {"a3b6167473100ee06e0c796c2955552b", "3abf34c3503b2a23a46efc619baef897", "415fad6271580a531d4179bc891d87a6"}},
    {"aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa",
     "54657374205573696e67204c6172676572205468616e20426c6f636b2d53697a65204b6579202d2048617368204b6579204669727374",
     {"60e431591ee0b67f0d8a26aacbf5b77f8e0bc6213728c5140546040f0ee37f54",
      "4ece084485813e9088d2c63a041bc5b44f9ef1012a2b588f3cd11f05033ac4c60c2ef6ab4030fe8296248df163f44952",
      "80b24263c7c1a3ebb71493c1dd7be8b49b46d1f41b4aeec1121b013783f8f3526b56d037e05f2598bd0fd2215d6a1e5295e64f73f63f0aec8b915a985d786598"}},
    {"aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa",
     "5468697320697320612074657374207573696e672061206c6172676572207468616e20626c6f636b2d73697a65206b657920616e642061206c6172676572207468616e20626c6f636b2d73697a6520646174612e20546865206b6579206e6565647320746f20626520686173686564206265666f7265206265696e6720757365642062792074686520484d414320616c676f726974686d2e",
     {"9b09ffa71b942fcb27635fbcd5b0e944bfdc63644f0713938a7f51535c3a35e2",
      "6617178e941f020d351e2f254e8fd32c602420feb0b8fb9adccebb82461e99c5a678cc31e799176d3860e6110c46523e",
      "e37b6a775dc87dbaa4dfa9f96e5e3ffddebd71f8867289865df5a32d20cdc944b6022cac3c4982b10d5eeb55c3e4de15134676fb6de0446065c97440fa8c6a58"}},
};

static void hkdf_case(
    const char *name, enum hmac_hash hash, const char *ikm_hex, const char *salt_hex, const char *info_hex,
    const char *prk_hex, const char *okm_hex)
{
    static uint8_t ikm[256], salt[256], info[256], prk[64], okm[256];
    size_t ikm_bytes = unhex(ikm_hex, ikm), salt_bytes = unhex(salt_hex, salt), info_bytes = unhex(info_hex, info);
    size_t bytes = strlen(okm_hex) / 2;
    expect(name, hkdf_extract(hash, salt, salt_bytes, ikm, ikm_bytes, prk));
    check(name, prk, hmac_size(hash), prk_hex);
    expect(name, hkdf_expand(hash, prk, hmac_size(hash), info, info_bytes, okm, bytes));
    check(name, okm, bytes, okm_hex);
    memset(okm, 0, sizeof(okm));
    expect(name, hkdf(hash, salt, salt_bytes, ikm, ikm_bytes, info, info_bytes, okm, bytes));
    check(name, okm, bytes, okm_hex);
}

int main(void)
{
    static const char *names[] = {"SHA-256", "SHA-384", "SHA-512"};
    static const enum hmac_hash hashes[] = {HMAC_SHA256, HMAC_SHA384, HMAC_SHA512};
    uint8_t key[256], data[256], mac[64];
    char name[64];
    for (size_t i = 0; i < sizeof(RFC4231) / sizeof(RFC4231[0]); ++i) {
        size_t key_bytes = unhex(RFC4231[i].key, key), data_bytes = unhex(RFC4231[i].data, data);
        for (unsigned h = 0; h < 3; ++h) {
            snprintf(name, sizeof(name), "RFC 4231 case %zu HMAC-%s", i + 1, names[h]);
            expect(name, hmac(hashes[h], key, key_bytes, data, data_bytes, mac));
            check(name, mac, strlen(RFC4231[i].mac[h]) / 2, RFC4231[i].mac[h]);
        }
    }
    expect(
        "digest sizes",
        hmac_size(HMAC_SHA256) == 32 && hmac_size(HMAC_SHA384) == 48 && hmac_size(HMAC_SHA512) == 64 &&
            !hmac_size((enum hmac_hash)7));

    /* RFC 5869 appendix A, cases 1-3 (the SHA-256 ones). */
    hkdf_case(
        "RFC 5869 case 1", HMAC_SHA256, "0b0b0b0b0b0b0b0b0b0b0b0b0b0b0b0b0b0b0b0b0b0b", "000102030405060708090a0b0c",
        "f0f1f2f3f4f5f6f7f8f9", "077709362c2e32df0ddc3f0dc47bba6390b6c73bb50f9c3122ec844ad7c2b3e5",
        "3cb25f25faacd57a90434f64d0362f2a2d2d0a90cf1a5a4c5db02d56ecc4c5bf34007208d5b887185865");
    hkdf_case(
        "RFC 5869 case 2", HMAC_SHA256,
        "000102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f202122232425262728292a2b2c2d2e2f303132333435363738393a3b3c3d3e3f404142434445464748494a4b4c4d4e4f",
        "606162636465666768696a6b6c6d6e6f707172737475767778797a7b7c7d7e7f808182838485868788898a8b8c8d8e8f909192939495969798999a9b9c9d9e9fa0a1a2a3a4a5a6a7a8a9aaabacadaeaf",
        "b0b1b2b3b4b5b6b7b8b9babbbcbdbebfc0c1c2c3c4c5c6c7c8c9cacbcccdcecfd0d1d2d3d4d5d6d7d8d9dadbdcdddedfe0e1e2e3e4e5e6e7e8e9eaebecedeeeff0f1f2f3f4f5f6f7f8f9fafbfcfdfeff",
        "06a6b88c5853361a06104c9ceb35b45cef760014904671014a193f40c15fc244",
        "b11e398dc80327a1c8e7f78c596a49344f012eda2d4efad8a050cc4c19afa97c59045a99cac7827271cb41c65e590e09da3275600c2f09b8367793a9aca3db71cc30c58179ec3e87c14c01d5c1f3434f1d87");
    hkdf_case(
        "RFC 5869 case 3", HMAC_SHA256, "0b0b0b0b0b0b0b0b0b0b0b0b0b0b0b0b0b0b0b0b0b0b", "", "",
        "19ef24a32c717b167f33a91d6f648bdf96596776afdb6377ac434c1c293ccb04",
        "8da4e775a563c18f715f802a063c5a31b8a11f5c5ee1879ec3454e5f3c738d2d9d201395faa4b61a96c8");
    /* HKDF-SHA-512 with the RFC 5869 inputs, from Python's hmac module. */
    hkdf_case(
        "HKDF-SHA-512 case 1 inputs", HMAC_SHA512, "0b0b0b0b0b0b0b0b0b0b0b0b0b0b0b0b0b0b0b0b0b0b",
        "000102030405060708090a0b0c", "f0f1f2f3f4f5f6f7f8f9",
        "665799823737ded04a88e47e54a5890bb2c3d247c7a4254a8e61350723590a26c36238127d8661b88cf80ef802d57e2f7cebcf1e00e083848be19929c61b4237",
        "832390086cda71fb47625bb5ceb168e4c8e26a1a16ed34d9fc7fe92c1481579338da362cb8d9f925d7cb");
    hkdf_case(
        "HKDF-SHA-512 case 2 inputs", HMAC_SHA512,
        "000102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f202122232425262728292a2b2c2d2e2f303132333435363738393a3b3c3d3e3f404142434445464748494a4b4c4d4e4f",
        "606162636465666768696a6b6c6d6e6f707172737475767778797a7b7c7d7e7f808182838485868788898a8b8c8d8e8f909192939495969798999a9b9c9d9e9fa0a1a2a3a4a5a6a7a8a9aaabacadaeaf",
        "b0b1b2b3b4b5b6b7b8b9babbbcbdbebfc0c1c2c3c4c5c6c7c8c9cacbcccdcecfd0d1d2d3d4d5d6d7d8d9dadbdcdddedfe0e1e2e3e4e5e6e7e8e9eaebecedeeeff0f1f2f3f4f5f6f7f8f9fafbfcfdfeff",
        "35672542907d4e142c00e84499e74e1de08be86535f924e022804ad775dde27ec86cd1e5b7d178c74489bdbeb30712beb82d4f97416c5a94ea81ebdf3e629e4a",
        "ce6c97192805b346e6161e821ed165673b84f400a2b514b2fe23d84cd189ddf1b695b48cbd1c8388441137b3ce28f16aa64ba33ba466b24df6cfcb021ecff235f6a2056ce3af1de44d572097a8505d9e7a9354e5796284151c2dd39c39b3cd3d8e50fcc383ebdec37476e03b721ef5efef873c281f018b8ca42e1245b2271f871ba6");
    hkdf_case(
        "HKDF-SHA-512 case 3 inputs, 100 bytes", HMAC_SHA512, "0b0b0b0b0b0b0b0b0b0b0b0b0b0b0b0b0b0b0b0b0b0b", "", "",
        "fd200c4987ac491313bd4a2a13287121247239e11c9ef82802044b66ef357e5b194498d0682611382348572a7b1611de54764094286320578a863f36562b0df6",
        "f5fa02b18298a72a8c23898a8703472c6eb179dc204c03425c970e3b164bf90fff22d04836d0e2343bacc4e7cb6045faaa698e0e3b3eb91331306def1db8319e8a699b5ee45ab993847dc4df75bde023692c8c0710a67a55123f10a8b2d8327f9eb138da");

    /* Keys at and past the block size, and data fed in uneven pieces. */
    static uint8_t long_data[768];
    for (unsigned i = 0; i < sizeof(long_data); ++i) { long_data[i] = (uint8_t)i; }
    for (unsigned i = 0; i < sizeof(key); ++i) { key[i] = (uint8_t)i; }
    struct hmac s;
    expect("64-byte key", hmac_init(&s, HMAC_SHA256, key, 64));
    for (size_t at = 0, step = 1; at < sizeof(long_data); at += step, step = step * 5 % 97 + 1) {
        hmac_update(&s, long_data + at, at + step <= sizeof(long_data) ? step : sizeof(long_data) - at);
    }
    hmac_final(&s, mac);
    check(
        "HMAC-SHA-256 64-byte key, pieces", mac, 32,
        "821181380797d4cd558c8a5e7ea77ae9ac4b3acb7e6adcc7284a7a06dc2c4e6d");
    expect("65-byte key", hmac(HMAC_SHA256, key, 65, "", 0, mac));
    check(
        "HMAC-SHA-256 65-byte key, no data", mac, 32,
        "93ff3114f20ef700222fc1c0334737a51a88740dc0dd2ce0ab3151f0a4a0e85a");
    expect("128-byte key", hmac_init(&s, HMAC_SHA512, key, 128));
    for (size_t at = 0, step = 3; at < sizeof(long_data); at += step, step = step * 7 % 131 + 1) {
        hmac_update(&s, long_data + at, at + step <= sizeof(long_data) ? step : sizeof(long_data) - at);
    }
    hmac_final(&s, mac);
    check(
        "HMAC-SHA-512 128-byte key, pieces", mac, 64,
        "90c825f148431452dc8adaee9b9ff517615e9ff76d279f9e4bc06d7cf13a78e45401d9a15dc756861bb1713079c794dcc57ee8db880bfac3f14d5df7a9dd0a3e");
    expect("129-byte key", hmac(HMAC_SHA512, key, 129, NULL, 0, mac));
    check(
        "HMAC-SHA-512 129-byte key, no data", mac, 64,
        "4c9a63858d91f627e81ebf4f7358851bcfda4208f018796ba3282539aadd0eefc73ab53a31da2bddfc933443fdad4b58aaacf99a3dac15b107544c9f6c4cd076");

    /* The longest output is 255 blocks; one byte more is refused. */
    static uint8_t okm[255 * 64 + 1];
    expect("HKDF-SHA-256 8160 bytes", hkdf(HMAC_SHA256, "salt", 4, "ikm", 3, "info", 4, okm, 255 * 32));
    check("HKDF-SHA-256 last 16 of 8160 bytes", okm + 255 * 32 - 16, 16, "7ec49a08915e6f50d16fecad12b8e8b9");
    expect("HKDF-SHA-256 8161 bytes refused", !hkdf(HMAC_SHA256, "salt", 4, "ikm", 3, "info", 4, okm, 255 * 32 + 1));
    expect("HKDF-SHA-512 16320 bytes", hkdf(HMAC_SHA512, "salt", 4, "ikm", 3, "info", 4, okm, 255 * 64));
    check("HKDF-SHA-512 last 16 of 16320 bytes", okm + 255 * 64 - 16, 16, "a2917909da239f6c7eecf88cc589e036");
    expect("HKDF-SHA-512 16321 bytes refused", !hkdf(HMAC_SHA512, "salt", 4, "ikm", 3, "info", 4, okm, 255 * 64 + 1));
    expect("HKDF refuses zero bytes", !hkdf(HMAC_SHA256, "s", 1, "i", 1, "", 0, okm, 0));
    expect("HKDF refuses a short PRK", !hkdf_expand(HMAC_SHA256, key, 31, "", 0, okm, 32));
    expect("HMAC refuses an unknown hash", !hmac((enum hmac_hash)3, "k", 1, "d", 1, mac));
    if (failed) {
        printf("%u of %u cases failed\n", failed, total);
        return 1;
    }
    printf("PASS: %u HMAC and HKDF cases (RFC 4231, RFC 5869, Python hmac values, limits).\n", total);
    return 0;
}
