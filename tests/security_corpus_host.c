#include "package_format.h"
#include "dns.h"
#include "ustar.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { CAPACITY = 2048, CASES = 1200 };
static uint32_t random_state = 0x5e291300;
static unsigned next_random(void)
{
    random_state ^= random_state << 13;
    random_state ^= random_state >> 17;
    random_state ^= random_state << 5;
    return random_state;
}

static void examine(unsigned kind, const unsigned char *data, size_t bytes)
{
    if (kind == 0) {
        if (package_sandbox_valid(data, bytes)) {
            assert(bytes == PACKAGE_SANDBOX_BYTES && data[12] == '/');
            assert(package_u32_le(data + 8) <= 15);
        }
    } else if (kind == 1) {
        if (package_fresh_valid(data, bytes, PACKAGE_ARCH_AARCH64, 150)) {
            assert(bytes == PACKAGE_FRESH_BYTES && data[8] == PACKAGE_ARCH_AARCH64);
            assert(package_u64_le(data + 24) <= 150 && package_u64_le(data + 32) > 150);
        }
    } else if (kind == 2) {
        struct ustar_index index;
        if (ustar_scan(data, bytes, &index)) {
            assert(index.count <= USTAR_MEMBERS);
            for (unsigned i = 0; i < index.count; ++i) {
                struct ustar_member member;
                assert((size_t)index.offsets[i] + USTAR_BLOCK <= bytes);
                ustar_member_at(data, index.offsets[i], &member);
                assert(member.bytes <= bytes - index.offsets[i] - USTAR_BLOCK);
            }
        }
    } else if (kind == 3) {
        struct dns_query query = {0};
        const unsigned char entropy[32] = {0x31, 0x13};
        assert(dns_begin(&query, "fixture.test", entropy) == BLOCK_OK);
        query.issued = query.written = true;
        dns_receive_tcp(&query, data, bytes);
        assert(query.type == DNS_A && query.id <= 65535 && query.received == 1);
    } else {
        assert(0);
    }
}

static size_t baseline(unsigned kind, unsigned char *data)
{
    memset(data, 0, CAPACITY);
    if (kind == 0) {
        memcpy(data, PACKAGE_SANDBOX_MAGIC, 8);
        data[8] = 3;
        memcpy(data + 12, "/data/fixture", 13);
        data[108] = 127;
        data[111] = 1;
        data[112] = 80;
        assert(package_sandbox_valid(data, PACKAGE_SANDBOX_BYTES));
        return PACKAGE_SANDBOX_BYTES;
    }
    if (kind == 1) {
        memcpy(data, PACKAGE_FRESH_MAGIC, 8);
        data[8] = PACKAGE_ARCH_AARCH64;
        data[16] = 1;
        data[24] = 100;
        data[32] = 200;
        data[40] = 160;
        assert(package_fresh_valid(data, PACKAGE_FRESH_BYTES, PACKAGE_ARCH_AARCH64, 150));
        return PACKAGE_FRESH_BYTES;
    }
    if (kind == 2) {
        assert(ustar_make_header(data, "fixture.txt", 4, false));
        memcpy(data + 512, "data", 4);
        return CAPACITY;
    }
    struct dns_query query = {0};
    const unsigned char entropy[32] = {0x31, 0x13};
    size_t bytes = 0;
    assert(dns_begin(&query, "fixture.test", entropy) == BLOCK_OK);
    assert(dns_encode(&query, data, CAPACITY, &bytes) == BLOCK_OK);
    data[2] = 0x81;
    data[3] = 0x80;
    data[7] = 1;
    const unsigned char answer[] = {0xc0, 0x0c, 0, 1, 0, 1, 0, 0, 0, 60, 0, 4, 192, 0, 2, 1};
    memcpy(data + bytes, answer, sizeof(answer));
    return bytes + sizeof(answer);
}

static void save_case(const char *path, unsigned kind, const unsigned char *data, size_t bytes)
{
    FILE *file = fopen(path, "wb");
    assert(file);
    assert(fputc((int)kind, file) != EOF);
    assert(fwrite(data, 1, bytes, file) == bytes);
    assert(!fclose(file));
}

int main(int argc, char **argv)
{
    unsigned char data[CAPACITY];
    if (argc == 3 && !strcmp(argv[1], "--replay")) {
        FILE *file = fopen(argv[2], "rb");
        assert(file);
        int kind = fgetc(file);
        assert(kind >= 0 && kind < 4);
        size_t bytes = fread(data, 1, sizeof(data), file);
        assert(fgetc(file) == EOF && !ferror(file));
        fclose(file);
        examine((unsigned)kind, data, bytes);
        return 0;
    }
    if (argc != 2) { return 2; }
    for (unsigned kind = 0; kind < 4; ++kind) {
        for (unsigned i = 0; i < CASES; ++i) {
            size_t bytes = baseline(kind, data);
            unsigned changes = 1 + next_random() % 8;
            for (unsigned n = 0; n < changes; ++n) {
                size_t offset = next_random() % bytes;
                data[offset] ^= (unsigned char)(1 + next_random() % 255);
            }
            if (i % 4 == 0) {
                bytes = next_random() % (bytes + 1);
            } else if (i % 4 == 1 && bytes < CAPACITY) {
                data[bytes++] = (unsigned char)next_random();
            }
            save_case(argv[1], kind, data, bytes);
            examine(kind, data, bytes);
        }
    }
    assert(!remove(argv[1]));
    puts("PASS: 4800 deterministic package, archive and DNS parser mutations; replay input retained on failure.");
    return 0;
}
