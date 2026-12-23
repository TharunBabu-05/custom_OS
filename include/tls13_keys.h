#ifndef OS_TLS13_KEYS_H
#define OS_TLS13_KEYS_H
#include <stdbool.h>
#include <stddef.h>

enum {
    TLS13_AES_128_GCM_SHA256 = 0x1301,
    TLS13_AES_256_GCM_SHA384 = 0x1302,
    TLS13_CHACHA20_POLY1305_SHA256 = 0x1303,
    TLS13_HASH_MAX = 48
};
struct tls13_key_schedule {
    unsigned suite;
    unsigned char client[TLS13_HASH_MAX], server[TLS13_HASH_MAX], master[TLS13_HASH_MAX];
};
size_t tls13_hash_size(unsigned suite);
void tls13_suite_hash(unsigned suite, const void *, size_t, unsigned char *);
bool tls13_suite_expand(
    unsigned suite, const unsigned char *secret, const char *label, const void *context, size_t context_bytes,
    void *out, size_t bytes);
bool tls13_suite_finished(unsigned suite, const unsigned char *secret, const unsigned char *digest, unsigned char *out);
bool tls13_handshake_keys(
    unsigned suite, const unsigned char shared[32], const unsigned char *hello_hash, struct tls13_key_schedule *);
bool tls13_handshake_psk(
    unsigned suite, const unsigned char shared[32], const unsigned char *hello_hash, const unsigned char *psk,
    struct tls13_key_schedule *);
bool tls13_psk_binder(unsigned suite, const unsigned char *psk, const void *, size_t, unsigned char *);
void tls13_hash(const void *, size_t, unsigned char digest[32]);
#endif
