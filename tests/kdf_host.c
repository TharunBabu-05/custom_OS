/* PBKDF2-HMAC-SHA-256 and scrypt (task 678): the RFC 7914 section 11 and
 * 12 vectors, values from Python's hashlib.pbkdf2_hmac and hashlib.scrypt
 * (long keys, odd lengths, r and p above 1), and parameter checks. */
#include "kdf.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static unsigned failed, total;
static void check(const char *name, const uint8_t *got, size_t n, const char *hex)
{
    char text[2 * 256 + 1];
    for (size_t i = 0; i < n; ++i) { snprintf(text + 2 * i, 3, "%02x", got[i]); }
    ++total;
    if (strlen(hex) != 2 * n || strcmp(text, hex)) {
        printf("FAIL %s: %s\n", name, text);
        ++failed;
    }
}
static void expect(const char *name, bool ok)
{
    ++total;
    if (!ok) {
        printf("FAIL %s\n", name);
        ++failed;
    }
}

static void pbkdf2_case(
    const char *name, const char *pass, size_t pass_bytes, const char *salt, uint32_t c, size_t n, const char *hex)
{
    uint8_t out[256];
    memset(out, 0xa5, sizeof(out));
    expect(name, pbkdf2_sha256(pass, pass_bytes, salt, strlen(salt), c, out, n));
    check(name, out, n, hex);
    expect("pbkdf2 writes only the requested bytes", out[n] == 0xa5);
}

static void scrypt_case(
    const char *name, const char *pass, size_t pass_bytes, const void *salt, size_t salt_bytes, uint64_t n, uint32_t r,
    uint32_t p, size_t bytes, const char *hex)
{
    size_t work = scrypt_work_bytes(n, r, p);
    expect(name, work == 128u * r * (n + p + 2));
    uint32_t *area = malloc(work);
    uint8_t out[256];
    expect(name, area && scrypt(pass, pass_bytes, salt, salt_bytes, n, r, p, area, work, out, bytes));
    check(name, out, bytes, hex);
    bool wiped = true;
    for (size_t i = 0; area && i < work / 4; ++i) { wiped &= !area[i]; }
    expect("scrypt wipes its work area", wiped);
    free(area);
}

int main(void)
{
    /* RFC 7914 section 11. */
    pbkdf2_case(
        "RFC 7914 passwd/salt c=1", "passwd", 6, "salt", 1, 64,
        "55ac046e56e3089fec1691c22544b605f94185216dde0465e68b9d57c20dacbc"
        "49ca9cccf179b645991664b39d77ef317c71b845b1e30bd509112041d3a19783");
    pbkdf2_case(
        "RFC 7914 Password/NaCl c=80000", "Password", 8, "NaCl", 80000, 64,
        "4ddcd8f60b98be21830cee5ef22701f9641a4418d04c0414aeff08876b34ab56"
        "a1d425a1225833549adb841b51c9b3176a272bdebba1d078478f62b397f33c8d");
    /* Python hashlib.pbkdf2_hmac('sha256', ...). */
    pbkdf2_case(
        "password/salt c=4096", "password", 8, "salt", 4096, 32,
        "c5e478d59288c841aa530db6845c4c8d962893a001ce4e11a4963873aa98134a");
    static char hundred[100];
    memset(hundred, 'x', sizeof(hundred));
    pbkdf2_case(
        "100-byte password, 40 bytes", hundred, sizeof(hundred), "long password", 4096, 40,
        "c1b3adc8e69310a4dcaecdd3a3aed12a6134fb02b0b6b52c62175f2e83f113246cb2348e53c3ee72");
    pbkdf2_case(
        "empty password and salt, 33 bytes", "", 0, "", 2, 33,
        "97398411d6aea43a77acef92226ab8278d4db0668bd1d7a76a725f7680ac45c504");
    uint8_t out[64];
    expect("pbkdf2 refuses zero iterations", !pbkdf2_sha256("a", 1, "b", 1, 0, out, 32));
    expect("pbkdf2 refuses zero bytes", !pbkdf2_sha256("a", 1, "b", 1, 1, out, 0));
    expect("pbkdf2 refuses a null output", !pbkdf2_sha256("a", 1, "b", 1, 1, NULL, 32));

    /* RFC 7914 section 12 (the fourth vector, N = 2^20, needs 1 GiB). */
    scrypt_case(
        "RFC 7914 empty N=16", "", 0, "", 0, 16, 1, 1, 64,
        "77d6576238657b203b19ca42c18a0497f16b4844e3074ae8dfdffa3fede21442"
        "fcd0069ded0948f8326a753a0fc81f17e8d3e0fb2e0d3628cf35e20c38d18906");
    scrypt_case(
        "RFC 7914 password/NaCl N=1024 r=8 p=16", "password", 8, "NaCl", 4, 1024, 8, 16, 64,
        "fdbabe1c9d3472007856e7190d01e9fe7c6ad7cbc8237830e77376634b373162"
        "2eaf30d92e22a3886ff109279d9830dac727afb94a83ee6d8360cbdfa2cc0640");
    scrypt_case(
        "RFC 7914 pleaseletmein N=16384 r=8", "pleaseletmein", 13, "SodiumChloride", 14, 16384, 8, 1, 64,
        "7023bdcb3afd7348461c06cd81fd38ebfda8fbba904f8e3ea9b543f6545da1f2"
        "d5432955613f0fcf62d49705242a9af9e61e85dc0d651e40dfcf017b45575887");
    /* Python hashlib.scrypt. */
    scrypt_case("r=2 p=3, 17 bytes", "OurOS", 5, "ukdf", 4, 32, 2, 3, 17, "5368cc0327c30504d189626326e17dc6c1");
    static uint8_t salt[200];
    for (unsigned i = 0; i < sizeof(salt); ++i) { salt[i] = (uint8_t)i; }
    static char eighty[80];
    memset(eighty, 'p', sizeof(eighty));
    scrypt_case(
        "80-byte password, 200-byte salt, p=2, 100 bytes", eighty, sizeof(eighty), salt, sizeof(salt), 256, 1, 2, 100,
        "3432c3806b622aadd18d7d9057662028ee1ece8906bd4c0c27149a3774db11d214244c456556d71056073314133f6065d5"
        "91d3f15e8500669231b8aa8eaa341566217d74bbea67be0469e9313af5a6bd0458f94cb9a9f30a4d9a5909c4404d7a904e"
        "ddd9");

    expect("N must be a power of two", !scrypt_work_bytes(24, 1, 1));
    expect("N must be above 1", !scrypt_work_bytes(1, 1, 1) && !scrypt_work_bytes(0, 1, 1));
    expect("N must be below 2^(16r)", !scrypt_work_bytes(65536, 1, 1) && scrypt_work_bytes(32768, 1, 1));
    expect("r and p must be positive", !scrypt_work_bytes(16, 0, 1) && !scrypt_work_bytes(16, 1, 0));
    expect("r*p must be below 2^30", !scrypt_work_bytes(16, 1u << 15, 1u << 15));
    expect("the work size must not overflow", !scrypt_work_bytes((uint64_t)1 << 62, 8, 1));
    /* N=16, r=1, p=1 needs 128 * 19 bytes; one spare word tests alignment. */
    static uint32_t small[128 * 19 / 4 + 1];
    expect("scrypt refuses a short work area", !scrypt("a", 1, "b", 1, 16, 1, 1, small, 128 * 19 - 4, out, 32));
    expect(
        "scrypt refuses a misaligned work area",
        !scrypt("a", 1, "b", 1, 16, 1, 1, (uint8_t *)small + 1, sizeof(small) - 1, out, 32));
    expect("scrypt accepts an exact work area", scrypt("a", 1, "b", 1, 16, 1, 1, small, 128 * 19, out, 32));
    if (failed) {
        printf("%u of %u cases failed\n", failed, total);
        return 1;
    }
    printf("PASS: %u PBKDF2 and scrypt cases (RFC 7914 vectors, Python hashlib values, parameter checks).\n", total);
    return 0;
}
