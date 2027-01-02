#ifndef OUROS_ENCODE_H
#define OUROS_ENCODE_H
/* Engines of base64, base32, od and shasum -c (task 626), independent of
 * files so host tests can drive them. */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef bool (*enc_write)(void *context, const char *data, size_t bytes);

/* RFC 4648 base64 (bits 6) or base32 (bits 5), streaming. wrap is the
 * output line length, 0 for none. */
struct enc_codec {
    bool base32, padded, failed;
    unsigned wrap, column, count;
    uint64_t value; /* the bits of the current group */
};
void enc_init(struct enc_codec *, bool base32, unsigned wrap);
bool enc_encode(struct enc_codec *, const unsigned char *data, size_t bytes, enc_write, void *context);
/* Writes the final group with padding and, when wrapping, a newline. */
bool enc_encode_end(struct enc_codec *, enc_write, void *context);
/* Decodes text, skipping newlines. Returns false when the output fails;
 * invalid input sets failed and stops decoding (bytes before it are out). */
bool enc_decode(struct enc_codec *, const char *text, size_t bytes, enc_write, void *context);
/* True when the input ended on a group boundary. */
bool enc_decode_end(struct enc_codec *);

/* od: one output line for up to 16 bytes at offset. type is one of x1 x2
 * x4 o1 o2 o4 d1 d2 d4 u1 u2 u4 c; radix is 'o', 'd', 'x' or 'n' for the
 * address. Multi-byte items are little-endian; a short group is padded
 * with zero bytes. */
bool enc_od_valid_type(const char *type);
bool enc_od_line(
    const char *type, char radix, uint64_t offset, const unsigned char *data, size_t bytes, enc_write, void *context);
bool enc_od_address(char radix, uint64_t offset, enc_write, void *context);

/* A checksum line "HEX  NAME" or "HEX *NAME" (sha256sum format): digest
 * bytes are 32 or 64. Returns the name, or NULL when the line is malformed. */
const char *enc_check_line(const char *line, unsigned char *digest, size_t *digest_bytes);
#endif
