#ifndef OUROS_BECH32_H
#define OUROS_BECH32_H
/* Bech32 and Bech32m (BIP-173, BIP-350), segwit addresses and Base58Check
 * (task 696). Buffers only: no allocation and no I/O. */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

enum bech32_encoding { BECH32_NONE, BECH32_BECH32, BECH32_BECH32M };
enum {
    BECH32_MAX = 90, /* the BIP-173 limit on a whole string */
    BECH32_HRP_MAX = 83, /* 90 less the separator and the 6-character checksum */
    BECH32_VALUES_MAX = 82, /* with a one-character HRP */
    BASE58_MAX = 256, /* bytes of a Base58 or Base58Check payload */
};

/* The string is lowercase "HRP1DATACHECKSUM" with a NUL; values are 5-bit.
 * False when the HRP is empty or has characters outside 33..126, a value is
 * over 31, or the string would not fit in BECH32_MAX or cap. */
bool bech32_encode(
    char *out, size_t cap, const char *hrp, const uint8_t *values, size_t count, enum bech32_encoding encoding);
/* Decodes text (not NUL-terminated): the HRP in lowercase into hrp (at
 * least BECH32_HRP_MAX + 1 bytes), the values before the checksum into
 * values (at least BECH32_VALUES_MAX). Mixed case, a bad character, an
 * overlong string or a bad checksum give BECH32_NONE. */
enum bech32_encoding bech32_decode(const char *text, size_t length, char *hrp, uint8_t *values, size_t *count);

/* Regroups bits: from 8-bit bytes to 5-bit values with padding, or from 5
 * to 8 without (padding over 4 bits or non-zero padding is refused). */
bool bech32_convert_bits(
    uint8_t *out, size_t *out_count, size_t cap, unsigned to_bits, const uint8_t *in, size_t in_count,
    unsigned from_bits, bool pad);

/* Segwit addresses: version 0 uses Bech32 and 1 to 16 Bech32m; programs
 * are 2 to 40 bytes, and 20 or 32 for version 0 (BIP-141). */
bool segwit_encode(char *out, size_t cap, const char *hrp, unsigned version, const uint8_t *program, size_t length);
/* Checks the address belongs to hrp (matched without case). */
bool segwit_decode(unsigned *version, uint8_t program[40], size_t *length, const char *hrp, const char *address);

/* Base58 with Bitcoin's alphabet; leading zero bytes become '1'. out gets
 * a NUL. The payload is at most BASE58_MAX bytes. */
bool base58_encode(char *out, size_t cap, const uint8_t *data, size_t bytes);
bool base58_decode(uint8_t *out, size_t *bytes, size_t cap, const char *text, size_t length);
/* Base58Check: the payload and the first four bytes of its double SHA-256. */
bool base58check_encode(char *out, size_t cap, const uint8_t *payload, size_t bytes);
bool base58check_decode(uint8_t *out, size_t *bytes, size_t cap, const char *text, size_t length);
#endif
