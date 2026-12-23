
#include "chacha_aead.h"
#include <stdio.h>
#include <string.h>

int main(void)
{
    uint8_t key[32], tag[16],
        text[] =
            "Ladies and Gentlemen of the class of '99: If I could offer you only one tip for the future, sunscreen would be it.";
    const uint8_t aad[] = {0x50, 0x51, 0x52, 0x53, 0xc0, 0xc1, 0xc2, 0xc3, 0xc4, 0xc5, 0xc6, 0xc7};
    const uint8_t nonce[] = {7, 0, 0, 0, 0x40, 0x41, 0x42, 0x43, 0x44, 0x45, 0x46, 0x47};
    const uint8_t expected[] = {0x1a, 0xe1, 0x0b, 0x59, 0x4f, 0x09, 0xe2, 0x6a,
                                0x7e, 0x90, 0x2e, 0xcb, 0xd0, 0x60, 0x06, 0x91};
    const uint8_t prefix[] = {0xd3, 0x1a, 0x8d, 0x34, 0x64, 0x8e, 0x60, 0xdb,
                              0x7b, 0x86, 0xaf, 0xbc, 0x53, 0xef, 0x7e, 0xc2};
    uint8_t original[sizeof(text)], sealed[sizeof(text)];
    memcpy(original, text, sizeof(text));
    for (unsigned i = 0; i < 32; ++i) { key[i] = (uint8_t)(128 + i); }
    chacha_seal(key, nonce, aad, sizeof(aad), text, sizeof(text) - 1, tag);
    if (memcmp(text, prefix, sizeof(prefix)) || memcmp(tag, expected, sizeof(tag))) { return 1; }
    memcpy(sealed, text, sizeof(text));
    tag[0] ^= 1;
    if (chacha_open(key, nonce, aad, sizeof(aad), text, sizeof(text) - 1, tag) || memcmp(text, sealed, sizeof(text))) {
        return 2;
    }
    tag[0] ^= 1;
    if (!chacha_open(key, nonce, aad, sizeof(aad), text, sizeof(text) - 1, tag) ||
        memcmp(text, original, sizeof(text))) {
        return 3;
    }
    puts("PASS: RFC 8439 ChaCha20-Poly1305 vector and authentication-before-decryption.");
    return 0;
}
