
#ifndef OUROS_CHACHA_AEAD_H
#define OUROS_CHACHA_AEAD_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* RFC 8439. Text can be transformed in place. Key, nonce, AAD and tag are separate. */
void chacha_seal(const uint8_t key[32],const uint8_t nonce[12],const void *aad,size_t aad_bytes,
                 void *text,size_t bytes,uint8_t tag[16]);
bool chacha_open(const uint8_t key[32],const uint8_t nonce[12],const void *aad,size_t aad_bytes,
                 void *text,size_t bytes,const uint8_t tag[16]);
#endif
