/* Signed attestation documents (task 595); see attest_doc.h. */
#include "attest_doc.h"
#include "crypto.h"
#include "libc.h"
#include "native_dev.h"
#include "sha256.h"
#include "user.h"

static bool hex_out(char *out, size_t capacity, size_t *used, const char *tag, const void *data, size_t bytes)
{
    const unsigned char *p = data;
    size_t need = strlen(tag) + 2 + 2 * bytes;
    if (*used + need >= capacity) { return false; }
    *used += (size_t)snprintf(out + *used, capacity - *used, "%s ", tag);
    for (size_t i = 0; i < bytes; ++i) { *used += (size_t)snprintf(out + *used, capacity - *used, "%02x", p[i]); }
    out[(*used)++] = '\n';
    out[*used] = 0;
    return true;
}

static int64_t import_key(void)
{
    struct uos_key_spec spec = {.type = UOS_KEY_P256, .scope = UOS_KEY_PROCESS};
    size_t bytes;
    if (!dev_read(ATTEST_KEY_PATH, spec.secret, sizeof(spec.secret), &bytes) || bytes != sizeof(spec.secret)) {
        crypto_wipe(&spec, sizeof(spec));
        return UOS_ENOENT;
    }
    /* One name per process: a previous document's key is revoked below. */
    memcpy(spec.name, "attest-device", sizeof("attest-device"));
    int64_t key = uos_call4(UOS_SYS_KEYCTL, UOS_KEY_IMPORT, (uintptr_t)&spec, 0, 0);
    crypto_wipe(&spec, sizeof(spec));
    return key;
}

/* A volume without file modes (OurFS v5) refuses chmod as unsupported. */
static bool restrict_mode(const char *path, unsigned mode, bool *restricted)
{
    int64_t result = uos_vfs_control(UOS_VFS_CHMOD, path, mode, 0);
    if (result == UOS_ERROR) { *restricted = false; }
    return !result || result == UOS_ERROR;
}

const char *attest_provision(bool replace, bool *restricted)
{
    *restricted = true;
    size_t bytes;
    unsigned char probe[32];
    if (!replace && dev_read(ATTEST_KEY_PATH, probe, sizeof(probe), &bytes) && bytes == sizeof(probe)) {
        crypto_wipe(probe, sizeof(probe));
        return 0;
    }
    struct uos_entry entry;
    bool present = !uos_stat(ATTEST_DIRECTORY, &entry) && entry.type == UOS_DIRECTORY;
    if (!present && uos_mkdir(ATTEST_DIRECTORY)) { return "cannot create " ATTEST_DIRECTORY; }
    if (!restrict_mode(ATTEST_DIRECTORY, 0700, restricted)) { return "cannot restrict " ATTEST_DIRECTORY; }
    for (unsigned attempt = 0; attempt < 8; ++attempt) {
        unsigned char scalar[32];
        if (uos_random(scalar, sizeof(scalar))) { return "no random bytes"; }
        int64_t fd = uos_open(ATTEST_KEY_PATH, UOS_WRITE | UOS_CREATE | UOS_TRUNC);
        bool written = fd >= 0 && uos_write_file((uint64_t)fd, scalar, sizeof(scalar)) == sizeof(scalar);
        if (fd >= 0) { (void)uos_close((uint64_t)fd); }
        crypto_wipe(scalar, sizeof(scalar));
        if (!written) { return "cannot write " ATTEST_KEY_PATH; }
        if (!restrict_mode(ATTEST_KEY_PATH, 0600, restricted)) { return "cannot restrict " ATTEST_KEY_PATH; }
        int64_t key = import_key(); /* the keyring checks the scalar is in range */
        if (key < 0) { continue; }
        unsigned char public_key[64];
        bool ok = !uos_key_public((uint64_t)key, public_key);
        (void)uos_call4(UOS_SYS_KEYCTL, UOS_KEY_REVOKE, (uint64_t)key, 0, 0);
        fd = ok ? uos_open(ATTEST_PUBLIC_PATH, UOS_WRITE | UOS_CREATE | UOS_TRUNC) : -1;
        ok = fd >= 0 && uos_write_file((uint64_t)fd, public_key, sizeof(public_key)) == sizeof(public_key);
        if (fd >= 0) { (void)uos_close((uint64_t)fd); }
        return ok ? 0 : "cannot write " ATTEST_PUBLIC_PATH;
    }
    return "the keyring refused every generated key";
}

size_t attest_document(const unsigned char nonce[32], char *out, size_t capacity)
{
    struct uos_attestation quote;
    if (capacity < 64 || uos_call4(UOS_SYS_ATTEST, UOS_ATTEST_QUOTE, (uintptr_t)nonce, (uintptr_t)&quote, 0)) {
        return 0;
    }
    size_t used = (size_t)snprintf(out, capacity, "OurOS attestation v1\n");
    bool ok = hex_out(out, capacity, &used, "nonce", nonce, 32) &&
        hex_out(out, capacity, &used, "quote", &quote, sizeof(quote));
    for (uint64_t sequence = quote.first; ok && quote.count && sequence <= quote.count; ++sequence) {
        struct uos_measurement event;
        ok = !uos_call4(UOS_SYS_ATTEST, UOS_ATTEST_EVENT, sequence, (uintptr_t)&event, 0) &&
            hex_out(out, capacity, &used, "event", &event, sizeof(event));
    }
    int64_t key = ok ? import_key() : UOS_ERROR;
    unsigned char public_key[64], digest[32], der[72];
    ok = key >= 0 && !uos_key_public((uint64_t)key, public_key) &&
        hex_out(out, capacity, &used, "public", public_key, sizeof(public_key));
    int64_t signed_bytes = 0;
    if (ok) {
        struct sha256 hash;
        sha256_init(&hash);
        sha256_update(&hash, out, used);
        sha256_final(&hash, digest);
        signed_bytes = uos_key_sign((uint64_t)key, digest, der);
        ok = signed_bytes > 0 && signed_bytes <= (int64_t)sizeof(der) &&
            hex_out(out, capacity, &used, "signature", der, (size_t)signed_bytes);
    }
    if (key >= 0) { (void)uos_call4(UOS_SYS_KEYCTL, UOS_KEY_REVOKE, (uint64_t)key, 0, 0); }
    return ok ? used : 0;
}
