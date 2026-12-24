#ifndef OUROS_KEYRING_H
#define OUROS_KEYRING_H
#include <stdbool.h>
#include <stddef.h>
#include "user_security.h"

struct aes256_xts;
struct key_identity {
    uint64_t owner;
    uint32_t uid;
    bool private_only;
};
int64_t keyring_add(struct key_identity, const struct uos_key_spec *, bool generate);
int64_t keyring_find(struct key_identity, const char name[UOS_KEY_NAME]);
/* P-256 work split for preemptible kernel jobs (kernel plan task 526):
 * prepare copies the secret (and for a signature the hash and a fresh
 * nonce) out of the keyring; run does the arithmetic on the copy, may run
 * on the compute task, and wipes the secret and nonce. A NULL hash asks
 * for the public key. */
struct keyring_job {
    unsigned char secret[32], nonce[32], hash[32], output[72];
    size_t bytes;
    bool sign, ok;
};
int64_t keyring_prepare(struct key_identity, uint64_t id, const unsigned char hash[32], struct keyring_job *);
void keyring_run(void *job);
int64_t keyring_public(struct key_identity, uint64_t, unsigned char out[64]);
int64_t keyring_sign(struct key_identity, uint64_t, const unsigned char hash[32], unsigned char der[72]);
int64_t keyring_mac(struct key_identity, uint64_t, const void *, size_t, unsigned char out[32]);
int64_t keyring_revoke(struct key_identity, uint64_t);
void keyring_drop(uint64_t owner);
void keyring_drop_uid(unsigned uid);
struct aes256_xts *keyring_disk_buffer(void);
void keyring_disk_clear(void);
bool keyring_command(const char *);
#endif
