#include "btree.h"
#include "compress.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>

static void put32(unsigned char *field, uint32_t value)
{
    for (unsigned i = 0; i < 4; ++i) { field[i] = (unsigned char)(value >> (8 * i)); }
}

static void refresh_checksums(unsigned char *image, size_t bytes)
{
    put32(image + 24, compression_crc32(image + BTREE_PAGE_BYTES, bytes - BTREE_PAGE_BYTES));
    put32(image + 28, compression_crc32(image, 28));
}

int main(void)
{
    static struct btree_data original, decoded;
    static unsigned char image[BTREE_IMAGE_BYTES];
    char key[BTREE_KEY_BYTES], value[BTREE_VALUE_BYTES];
    original.generation = UINT64_C(0x10000002a);
    size_t size = btree_encode(&original, image, sizeof(image));
    assert(size == 2 * BTREE_PAGE_BYTES);
    assert(btree_decode(image, size, &decoded) && !decoded.count);
    assert(!btree_search(image, "absent"));

    for (unsigned i = BTREE_RECORDS; i > 0; --i) {
        snprintf(key, sizeof(key), "key-%03u", i - 1);
        snprintf(value, sizeof(value), "value-%u", i - 1);
        assert(btree_put(&original, key, value));
    }
    assert(!btree_put(&original, "extra", "full"));
    assert(!btree_put(&original, "", "empty"));
    assert(btree_put(&original, "key-128", "replaced"));
    size = btree_encode(&original, image, sizeof(image));
    assert(size && btree_decode(image, size, &decoded));
    assert(decoded.generation == original.generation && decoded.count == BTREE_RECORDS);
    assert(!memcmp(original.records, decoded.records, decoded.count * sizeof(*decoded.records)));
    for (unsigned i = 0; i < BTREE_RECORDS; ++i) {
        snprintf(key, sizeof(key), "key-%03u", i);
        const char *result = btree_search(image, key);
        assert(result && !strcmp(result, btree_get(&original, key)));
    }
    assert(!btree_search(image, "absent") && !btree_search(image, "key-999"));
    assert(!strcmp(btree_search(image, "key-128"), "replaced"));

    const unsigned char prior = image[BTREE_PAGE_BYTES];
    image[BTREE_PAGE_BYTES] = 255;
    assert(!btree_decode(image, size, &decoded));
    refresh_checksums(image, size);
    assert(!btree_decode(image, size, &decoded));
    assert(decoded.count == BTREE_RECORDS);
    image[BTREE_PAGE_BYTES] = prior;
    refresh_checksums(image, size);
    unsigned char *child = image + size - BTREE_PAGE_BYTES + 8 + BTREE_KEY_BYTES;
    child[0] = 0;
    refresh_checksums(image, size);
    assert(!btree_decode(image, size, &decoded));
    assert(!btree_decode(image, size - 1, &decoded));

    for (unsigned i = 0; i < BTREE_RECORDS; i += 2) {
        snprintf(key, sizeof(key), "key-%03u", i);
        assert(btree_delete(&original, key));
        assert(!btree_delete(&original, key));
    }
    size = btree_encode(&original, image, sizeof(image));
    assert(size && btree_decode(image, size, &decoded) && decoded.count == BTREE_RECORDS / 2);
    assert(!btree_search(image, "key-128") && !strcmp(btree_search(image, "key-129"), "value-129"));
    puts("PASS: B+Tree multilevel lookup, updates, deletion, roundtrip and corruption rejection.");
    return 0;
}
