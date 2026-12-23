#include "accounts.h"
#include "crypto.h"

bool account_password_hash(const void *pass, size_t bytes, const unsigned char salt[16], unsigned char hash[32])
{
    enum { ROUNDS = 120000 };
    if (!pass || !bytes || bytes > UOS_PASSWORD_MAX || !salt || !hash) { return false; }
    const unsigned char block[] = {0, 0, 0, 1};
    const struct crypto_span first[] = {{salt, 16}, {block, sizeof(block)}};
    unsigned char u[32], next[32], combined[32];
    if (!hmac_sha256(pass, bytes, first, 2, u)) { return false; }
    for (unsigned i = 0; i < 32; ++i) { combined[i] = u[i]; }
    bool ok = true;
    const struct crypto_span prior = {u, 32};
    for (unsigned round = 1; round < ROUNDS; ++round) {
        if (!hmac_sha256(pass, bytes, &prior, 1, next)) {
            ok = false;
            break;
        }
        for (unsigned i = 0; i < 32; ++i) {
            combined[i] ^= next[i];
            u[i] = next[i];
        }
    }
    if (ok) {
        for (unsigned i = 0; i < 32; ++i) { hash[i] = combined[i]; }
    }
    crypto_wipe(u, sizeof(u));
    crypto_wipe(next, sizeof(next));
    crypto_wipe(combined, sizeof(combined));
    return ok;
}
