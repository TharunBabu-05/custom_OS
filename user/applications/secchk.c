#include "user.h"
#include "libc.h"
#include "crypto.h"
#include "crypto_ce.h"
#include "aes.h"
#include "aes_gcm.h"
#include "ecdsa.h"
#include <string.h>

static bool test_crypto(bool require_ce)
{
    static const unsigned char sha[32] = {0xba, 0x78, 0x16, 0xbf, 0x8f, 0x01, 0xcf, 0xea, 0x41, 0x41, 0x40,
                                          0xde, 0x5d, 0xae, 0x22, 0x23, 0xb0, 0x03, 0x61, 0xa3, 0x96, 0x17,
                                          0x7a, 0x9c, 0xb4, 0x10, 0xff, 0x61, 0xf2, 0x00, 0x15, 0xad};
    static const unsigned char ciphertext[16] = {0x03, 0x88, 0xda, 0xce, 0x60, 0xb6, 0xa3, 0x92,
                                                 0xf3, 0x28, 0xc2, 0xb9, 0x71, 0xb2, 0xfe, 0x78};
    static const unsigned char auth_tag[16] = {0xab, 0x6e, 0x47, 0xd4, 0x2c, 0xec, 0x13, 0xbd,
                                               0xf5, 0x3a, 0x67, 0xb2, 0x12, 0x57, 0xbd, 0xdf};
    unsigned mask = crypto_ce_features(), all = UOS_SYSTEM_AES | UOS_SYSTEM_SHA2 | UOS_SYSTEM_PMULL;
    struct sha256 h;
    unsigned char output[32], zero[16] = {0}, nonce[12] = {0}, data[16] = {0}, tag[16];
    sha256_init(&h);
    sha256_update(&h, "abc", 3);
    sha256_final(&h, output);
    printf("Crypto features=%u\n", mask);
    if ((require_ce && (mask & all) != all) || !crypto_equal(output, sha, 32) ||
        !aes128_decrypt(zero, ciphertext, output) || !crypto_equal(output, (unsigned char[16]){[15] = 2}, 16) ||
        !aes128_encrypt(zero, output, output) || !crypto_equal(output, ciphertext, 16) ||
        !aes128_gcm_seal(zero, nonce, NULL, 0, data, 16, tag) || !crypto_equal(data, ciphertext, 16) ||
        !crypto_equal(tag, auth_tag, 16)) {
        return false;
    }
    tag[0] ^= 1;
    if (aes128_gcm_open(zero, nonce, NULL, 0, data, 16, tag) || !crypto_equal(data, ciphertext, 16)) { return false; }
    tag[0] ^= 1;
    return aes128_gcm_open(zero, nonce, NULL, 0, data, 16, tag) && crypto_equal(data, zero, 16);
}

static void extend(const char *tag, const void *first, size_t n, const void *next, size_t bytes, unsigned char out[32])
{
    struct sha256 hash;
    sha256_init(&hash);
    sha256_update(&hash, tag, uos_length(tag));
    sha256_update(&hash, first, n);
    sha256_update(&hash, next, bytes);
    sha256_final(&hash, out);
}

static bool attest(void)
{
    struct uos_attestation quote, other;
    unsigned char nonce[32] = {6}, digest[32];
    if (uos_call4(UOS_SYS_ATTEST, UOS_ATTEST_QUOTE, (uintptr_t)nonce, (uintptr_t)&quote, 0) || quote.version != 1 ||
        !quote.first || quote.count < quote.first ||
        uos_call4(UOS_SYS_ATTEST, UOS_ATTEST_QUOTE, 0, (uintptr_t)&other, 0) != UOS_EFAULT) {
        return false;
    }
    extend("OurOS software quote v1", nonce, sizeof(nonce), &quote, offsetof(struct uos_attestation, binding), digest);
    if (!crypto_equal(digest, quote.binding, 32)) { return false; }
    ++nonce[0];
    if (uos_call4(UOS_SYS_ATTEST, UOS_ATTEST_QUOTE, (uintptr_t)nonce, (uintptr_t)&other, 0) ||
        !crypto_equal(quote.tip, other.tip, 32) || crypto_equal(quote.binding, other.binding, 32)) {
        return false;
    }
    memcpy(digest, quote.base, 32);
    bool elf = false, dtb = false, config = false;
    for (uint64_t i = quote.first; i <= quote.count; ++i) {
        struct uos_measurement event;
        if (uos_call4(UOS_SYS_ATTEST, UOS_ATTEST_EVENT, i, (uintptr_t)&event, 0) || event.sequence != i) {
            return false;
        }
        extend("OurOS measurement v1", digest, 32, &event, offsetof(struct uos_measurement, chain), digest);
        if (!crypto_equal(digest, event.chain, 32)) { return false; }
        elf |= event.kind == UOS_MEASURE_ELF &&
            (!(quote.flags & UOS_ATTEST_ENFORCING) || (event.flags & UOS_MEASURE_SIGNED));
        dtb |= event.kind == UOS_MEASURE_DTB;
        config |= event.kind == UOS_MEASURE_BOOT_CONFIG;
    }
    printf("Measured entries=%llu enforcing=%u\n", (unsigned long long)quote.count, quote.flags);
    return elf && dtb && config && crypto_equal(digest, quote.tip, 32);
}

static bool
check_keys(const struct uos_key_spec *process, const struct uos_key_spec *user, int64_t private, int64_t shared)
{
    if (uos_key_find(process->name) != private || uos_key_find(user->name) != shared ||
        uos_call2(UOS_SYS_KEYCTL, UOS_KEY_IMPORT, (uintptr_t)process) != UOS_EEXIST) {
        return false;
    }
    unsigned char proof[72], public[64], r[32], s[32], expected[32], digest[32] = {42};
    struct crypto_span span = {"fixture", 7};
    if (uos_call(
            UOS_SYS_KEYCTL, UOS_KEY_MAC, (uint64_t)private, (uintptr_t)span.data, (uintptr_t)proof, span.length, 0) ||
        !hmac_sha256(process->secret, 32, &span, 1, expected) || !crypto_equal(proof, expected, 32) ||
        uos_key_public((uint64_t)shared, public)) {
        return false;
    }
    int64_t bytes = uos_key_sign((uint64_t)shared, digest, proof);
    if (bytes < 0 || !ecdsa_p256_decode_der(proof, (size_t)bytes, r, s) || !ecdsa_p256_verify(public, digest, r, s)) {
        return false;
    }
    int64_t child = uos_fork();
    if (child < 0) { return false; }
    if (!child) {
        bool ok = uos_key_find(process->name) == UOS_ENOENT && uos_key_find(user->name) == shared &&
            !uos_policy_restrict(0) && uos_key_find(user->name) == UOS_ENOENT &&
            uos_key_public((uint64_t)shared, public) == UOS_ENOENT;
        (void)uos_call2(UOS_SYS_EXIT, ok ? 0 : 10, 0);
        return false;
    }
    return !uos_wait((uint64_t)child);
}

static bool keyring(void)
{
    const struct uos_key_spec process = {
        .name = "private", .type = UOS_KEY_HMAC, .scope = UOS_KEY_PROCESS, .secret = {0x4b, 0x65, 0x79}};
    struct uos_key_spec user = {.type = UOS_KEY_P256, .scope = UOS_KEY_UID};
    snprintf(user.name, sizeof(user.name), "secchk-%llx", (unsigned long long)uos_getpid());
    int64_t private = uos_call2(UOS_SYS_KEYCTL, UOS_KEY_IMPORT, (uintptr_t)&process);
    if (private <= 0) {
        printf("Key import failed (%lld).\n", (long long)private);
        return false;
    }
    int64_t shared = uos_call2(UOS_SYS_KEYCTL, UOS_KEY_GENERATE, (uintptr_t)&user);
    if (shared <= 0) { printf("Key generation failed (%lld).\n", (long long)shared); }
    bool ok = shared > 0 && check_keys(&process, &user, private, shared);
    if (shared > 0 && uos_call2(UOS_SYS_KEYCTL, UOS_KEY_REVOKE, (uint64_t)shared)) { ok = false; }
    if (uos_call2(UOS_SYS_KEYCTL, UOS_KEY_REVOKE, (uint64_t)private)) { ok = false; }
    return ok && uos_key_find(user.name) == UOS_ENOENT;
}

static bool denials(void)
{
    /* Wait briefly so a parent shell reaches CHILD_WAIT before login audit checks. */
    (void)uos_sleep_ms(10);
    const struct uos_login login = {.name = "invalid", .password = {'x'}, .bytes = 1};
    if (uos_call2(UOS_SYS_CREDENTIALS, UOS_CREDENTIAL_LOGIN, (uintptr_t)&login) != UOS_EACCES) { return false; }
    struct uos_syscall_filter filter = {0};
    filter.rule[UOS_SYS_TIME_MS] = (uint8_t)-UOS_EACCES;
    if (uos_filter_restrict(&filter) || uos_time_ms() != UOS_EACCES) { return false; }
    int64_t child = uos_fork();
    if (child < 0) { return false; }
    if (!child) {
        bool ok = !uos_policy_restrict(0) && uos_open("/tmp/no-access", UOS_CREATE | UOS_WRITE) == UOS_EACCES;
        (void)uos_call2(UOS_SYS_EXIT, ok ? 0 : 11, 0);
        return false;
    }
    /* The audit file stays append-only even for the administrative shell. */
    return !uos_wait((uint64_t)child) && uos_open("/data/.audit", UOS_WRITE | UOS_CREATE | UOS_TRUNC) < 0 &&
        uos_replace("/data/.audit", "invalid", 7) < 0 && uos_remove("/data/.audit", 0) < 0;
}

int app_main(void)
{
    char verb[16];
    if (uos_arg(1, verb, sizeof(verb)) <= 0) { return 2; }
    bool passed;
    if (!strcmp(verb, "attest")) {
        passed = attest();
    } else if (!strcmp(verb, "keyring")) {
        passed = keyring();
    } else if (!strcmp(verb, "audit")) {
        passed = denials();
    } else if (!strcmp(verb, "crypto") || !strcmp(verb, "ce")) {
        passed = test_crypto(!strcmp(verb, "ce"));
    } else {
        return 2;
    }
    printf("%s: security %s.\n", passed ? "PASS" : "FAIL", verb);
    return !passed;
}
