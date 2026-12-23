#include "compress.h"
#include <stdio.h>
#include <string.h>
#include <assert.h>
#include "host_assert.h"

static unsigned char original[160000], packed[181000], output[160000];
static size_t read_file(const char *path, void *data, size_t cap)
{
    FILE *file = fopen(path, "rb");
    assert(file);
    size_t n = fread(data, 1, cap, file);
    assert(!ferror(file) && fgetc(file) == EOF && !fclose(file));
    return n;
}
int main(int argc, char **argv)
{
    assert(argc == 4);
    size_t size = read_file(argv[1], original, sizeof(original));
    size_t n = read_file(argv[2], packed, sizeof(packed)), bytes;
    assert(n > 18 && ((packed[10] >> 1) & 3) == 2);
    assert(gzip_unpack(packed, n, output, sizeof(output), &bytes) && bytes == size && !memcmp(original, output, size));
    assert(!gzip_unpack(packed, n, output, size - 1, &bytes) && !bytes);
    assert(!gzip_unpack(packed, n - 1, output, sizeof(output), &bytes) && !bytes);
    packed[n - 8] ^= 1;
    assert(!gzip_unpack(packed, n, output, sizeof(output), &bytes));
    assert(gzip_pack(original, size, packed, sizeof(packed), &n) && n < size);
    FILE *check = fopen(argv[3], "wb");
    assert(check && fwrite(packed, 1, n, check) == n && !fclose(check));
    assert(gzip_unpack(packed, n, output, sizeof(output), &bytes) && bytes == size && !memcmp(original, output, size));
    assert(
        gzip_pack(NULL, 0, packed, sizeof(packed), &n) && gzip_unpack(packed, n, output, sizeof(output), &bytes) &&
        !bytes);
    assert(lz4_pack(original, size, packed, sizeof(packed), &n) && n < size);
    assert(lz4_unpack(packed, n, output, sizeof(output), &bytes) && bytes == size && !memcmp(original, output, size));
    static const unsigned char block[] = {0x4a, 'a', 'b', 'c', 'd', 4, 0, 0x50, '1', '2', '3', '4', '5'};
    const char *expected = "abcdabcdabcdabcdab12345";
    assert(
        lz4_unpack(block, sizeof(block), output, sizeof(output), &bytes) && bytes == strlen(expected) &&
        !memcmp(expected, output, bytes));
    assert(!lz4_unpack(block, sizeof(block) - 1, output, sizeof(output), &bytes));
    assert(!lz4_unpack(block, sizeof(block), output, 5, &bytes));
    puts(
        "PASS: gzip dynamic Huffman input, emitted fixed Huffman data, CRC/size bounds, and LZ4 overlap and truncation.");
    return 0;
}
