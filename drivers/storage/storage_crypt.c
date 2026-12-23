#include "storage_crypt.h"
#include "accounts.h"
#include "crypto.h"
#include <string.h>

static const unsigned char magic[8] = {'O', 'U', 'R', 'C', 'R', 'Y', 'P', '1'};

bool storage_crypt_present(const unsigned char header[512]) { return crypto_equal(header, magic, sizeof(magic)); }

static void geometry(unsigned char *out, uint32_t start, uint32_t sectors)
{
    for (unsigned i = 0; i < 4; ++i) {
        out[i] = (unsigned char)(start >> (i * 8));
        out[4 + i] = (unsigned char)(sectors >> (i * 8));
    }
}

static bool derive(
    const unsigned char *header, const void *password, size_t length, struct aes256_xts *keys, unsigned char result[32])
{
    static const char label[] = "OurFS-Crypt XTS plus header verification";
    unsigned char stretched[32], material[96];
    const unsigned char *salt = header + 8;
    const struct crypto_span authenticated = {header, 32};
    bool ok = account_password_hash(password, length, salt, stretched) &&
        hkdf_sha256(salt, 16, stretched, sizeof(stretched), label, sizeof(label) - 1, material, sizeof(material)) &&
        hmac_sha256(material + 64, 32, &authenticated, 1, result) && aes256_xts_init(keys, material);
    crypto_wipe(stretched, sizeof(stretched));
    crypto_wipe(material, sizeof(material));
    return ok;
}

bool storage_crypt_header(
    unsigned char header[512], const unsigned char salt[16], const void *password, size_t length, uint32_t start,
    uint32_t sectors, struct aes256_xts *keys)
{
    memset(header, 0, 512);
    memcpy(header, magic, sizeof(magic));
    memcpy(header + 8, salt, 16);
    geometry(header + 24, start, sectors);
    return derive(header, password, length, keys, header + 32);
}

bool storage_crypt_unlock(
    const unsigned char header[512], const void *password, size_t length, uint32_t start, uint32_t sectors,
    struct aes256_xts *keys)
{
    unsigned char expected[8], tag[32];
    geometry(expected, start, sectors);
    bool ok = storage_crypt_present(header) && crypto_equal(expected, header + 24, sizeof(expected)) &&
        derive(header, password, length, keys, tag) && crypto_equal(tag, header + 32, sizeof(tag));
    crypto_wipe(tag, sizeof(tag));
    if (!ok) { crypto_wipe(keys, sizeof(*keys)); }
    return ok;
}

static bool contains(const struct storage_crypt *state, uint64_t lba)
{ return lba >= state->start && lba - state->start < state->sectors; }

static enum block_result read_sector(void *context, uint64_t lba, unsigned char *data)
{
    struct storage_crypt *state = context;
    if (lba && !contains(state, lba)) { return BLOCK_RANGE; }
    enum block_result r = block_read(&state->raw, lba, data);
    if (r == BLOCK_OK && lba) {
        aes256_xts_sector(state->kernel_keys ? state->kernel_keys : &state->keys, lba - state->start, data, true);
    }
    return r;
}
static enum block_result write_sector(void *context, uint64_t lba, const unsigned char *data)
{
    struct storage_crypt *state = context;
    if (!contains(state, lba)) { return BLOCK_RANGE; }
    unsigned char encrypted[512];
    memcpy(encrypted, data, sizeof(encrypted));
    aes256_xts_sector(state->kernel_keys ? state->kernel_keys : &state->keys, lba - state->start, encrypted, false);
    enum block_result r = block_write(&state->raw, lba, encrypted);
    crypto_wipe(encrypted, sizeof(encrypted));
    return r;
}
static enum block_result flush(void *context) { return block_flush(&((struct storage_crypt *)context)->raw); }

struct block_device storage_crypt_device(struct storage_crypt *state)
{
    bool writable = state->raw.write && state->raw.flush;
    return (struct block_device){
        .name = "OurFS-Crypt",
        .sectors = state->raw.sectors,
        .capacity_known = state->raw.capacity_known,
        .read = read_sector,
        .context = state,
        .write = writable ? write_sector : NULL,
        .flush = writable ? flush : NULL};
}
