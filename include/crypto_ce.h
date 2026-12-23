#ifndef OUROS_CRYPTO_CE_H
#define OUROS_CRYPTO_CE_H
#include <stdbool.h>
#include <stdint.h>
unsigned crypto_ce_features(void);
void crypto_sha256_ce(uint32_t state[8], const uint32_t schedule[64], const uint32_t constants[64]);
void crypto_aes_ce(const void *round_keys, unsigned rounds, bool decrypt, const void *input, void *output);
void crypto_pmull_ce(const unsigned char a[16], const unsigned char b[16], uint64_t product[4]);
#endif
