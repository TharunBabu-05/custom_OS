#ifndef OUROS_HUFFMAN_H
#define OUROS_HUFFMAN_H
/* uhuff (task 704): canonical Huffman coding of bytes, independent of files
 * so host tests can drive it. A compressed file is, in little-endian order:
 *
 *   "UHF1", the original size (8 bytes), its CRC-32 (4 bytes, as zlib's);
 *   then, unless the size is 0, the code table:
 *     the number of distinct bytes minus one (1 byte), the longest code
 *     length M (1 byte), how many codes have each length 1 .. M-1 (M-1
 *     bytes; length M has the rest), and the bytes in canonical order
 *     (by code length, then by value);
 *   then the codes, first bit in the high bit of each byte, with zero bits
 *   after the last code.
 *
 * The table must describe a complete prefix code, except that a file with
 * one distinct byte codes it with the single 1-bit code 0. Codes are at
 * most HF_MAX_BITS long: if Huffman's algorithm makes a longer one, the
 * counts are halved until it does not. */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

enum {
    HF_SYMBOLS = 256,
    HF_MAX_BITS = 24,
    HF_FIXED = 16,
    HF_TABLE_MAX = 2 + HF_MAX_BITS + HF_SYMBOLS,
    HF_BUFFER = 512
};

typedef bool (*hf_write)(void *context, const void *data, size_t bytes);

/* CRC-32 (IEEE 802.3, reflected, as zlib's crc32): start with 0. */
uint32_t hf_crc32(uint32_t crc, const void *data, size_t bytes);
void hf_count(uint64_t freq[HF_SYMBOLS], const void *data, size_t bytes);
/* Huffman code lengths for these counts (0 for absent bytes, 1 when only
 * one byte occurs), none longer than HF_MAX_BITS. */
void hf_lengths(const uint64_t freq[HF_SYMBOLS], uint8_t length[HF_SYMBOLS]);
/* The number of code bits for these counts and lengths. */
uint64_t hf_code_bits(const uint64_t freq[HF_SYMBOLS], const uint8_t length[HF_SYMBOLS]);
/* Shannon entropy of the counts in bits per byte, with 20 fraction bits.
 * Exact to about 2^-16 for inputs below 2^32 bytes. */
uint64_t hf_entropy_q20(const uint64_t freq[HF_SYMBOLS]);
/* The size of the compressed file. */
uint64_t hf_compressed_size(const uint64_t freq[HF_SYMBOLS], const uint8_t length[HF_SYMBOLS]);

struct hf_encoder {
    uint32_t code[HF_SYMBOLS];
    uint8_t length[HF_SYMBOLS];
    uint64_t bits, size, coded;
    unsigned pending; /* bits in bits not yet written */
    size_t used;
    hf_write write;
    void *context;
    unsigned char out[HF_BUFFER];
};
/* Writes the header of a file of size bytes with this CRC, coded with these
 * lengths (from hf_lengths). False when the lengths are not a code
 * hf_lengths makes or the write fails. */
bool hf_encode_begin(
    struct hf_encoder *, const uint8_t length[HF_SYMBOLS], uint64_t size, uint32_t crc, hf_write, void *context);
/* False for a byte without a code, or when a write fails. */
bool hf_encode(struct hf_encoder *, const void *data, size_t bytes);
/* Writes the last bits; false unless exactly size bytes were coded. */
bool hf_encode_end(struct hf_encoder *);

enum hf_status {
    HF_OK,
    HF_BAD_MAGIC,
    HF_BAD_TABLE,
    HF_TRUNCATED,
    HF_TRAILING,
    HF_BAD_PADDING,
    HF_BAD_CODE,
    HF_BAD_CRC,
    HF_WRITE_FAILED
};
const char *hf_status_text(enum hf_status);

struct hf_decoder {
    enum hf_status status;
    unsigned char header[HF_FIXED + HF_TABLE_MAX];
    size_t header_used, header_need;
    uint64_t size, produced;
    uint32_t crc, expected_crc;
    unsigned stage, symbols, longest;
    uint16_t count[HF_MAX_BITS + 1];
    uint8_t symbol[HF_SYMBOLS];
    uint32_t code, first, index; /* the code being read: puff's decoder */
    unsigned length;
    bool table_ready, done;
    size_t used;
    unsigned char out[HF_BUFFER];
};
void hf_decode_init(struct hf_decoder *);
/* Decodes the next piece of a compressed file, writing output as it goes
 * (write may be NULL to check a file only). After an error every call
 * returns it again. */
enum hf_status hf_decode(struct hf_decoder *, const void *data, size_t bytes, hf_write, void *context);
/* At the end of the input: writes what is left, then checks that the file
 * was complete and its CRC matches. */
enum hf_status hf_decode_end(struct hf_decoder *, hf_write, void *context);
#endif
