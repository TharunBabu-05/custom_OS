#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>
#include <string.h>
#include <assert.h>
#include "elf_app.h"
#include "dns.h"
#include "firewall.h"
#include "ssh2.h"
#include "tls13_client.h"

int LLVMFuzzerTestOneInput(const uint8_t *, size_t);

#if FUZZ_KIND == 1 || FUZZ_KIND == 2
struct input {
    const uint8_t *data;
    size_t size;
};
static bool read_bytes(void *context, void *out, size_t size)
{
    struct input *in = context;
    if (size > in->size) { return false; }
    if (size) {
        memcpy(out, in->data, size);
        in->data += size;
        in->size -= size;
    }
    return true;
}
static bool discard(void *context, const void *data, size_t size)
{
    (void)context;
    (void)data;
    (void)size;
    return true;
}
static bool no_entropy(void *context, void *data, size_t size)
{
    (void)context;
    (void)data;
    (void)size;
    return false;
}
#endif

#if FUZZ_KIND == 0
static bool resolve(void *context, const char *name, uint64_t *value)
{
    (void)context;
    (void)name;
    *value = APP_LARGE_BASE;
    return true;
}
static bool store(void *context, uint64_t address, uint64_t value)
{
    (void)value;
    assert(app_elf_writable(context, address, 8));
    return true;
}
#elif FUZZ_KIND == 1
static bool no_signature(void *context, const unsigned char digest[32], unsigned char out[72], size_t *bytes)
{
    (void)context;
    (void)digest;
    (void)out;
    (void)bytes;
    return false;
}
static bool reject_cert(const struct pinned_cert *cert, void *context)
{
    (void)cert;
    (void)context;
    return false;
}
#endif

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
#if FUZZ_KIND == 0
    struct app_image_plan plan = {0};
    if (app_elf_plan(data, size, &plan) == APP_ELF_OK) {
        assert(plan.count && plan.count <= APP_ELF_MAX_SEGMENTS);
        for (unsigned i = 0; i < plan.count; ++i) {
            const struct app_segment *segment = &plan.segments[i];
            assert(segment->offset <= size && segment->filesz <= size - segment->offset);
            assert((segment->flags & (APP_PF_W | APP_PF_X)) != (APP_PF_W | APP_PF_X));
        }
        struct app_elf_dynamic dynamic;
        if (app_elf_dynamic(data, &plan, &dynamic)) {
            (void)app_elf_relocate(data, &plan, &dynamic, resolve, store, &plan);
        }
    }
#elif FUZZ_KIND == 1
    struct input in = {data, size};
    const struct tls13_io io = {&in, read_bytes, discard, no_entropy};
    struct tls13_channel channel = {0};
    const struct tls13_certificate certificate = {data, size};
    const struct tls13_identity identity = {.chain = &certificate, .count = 1, .sign = no_signature};
    (void)tls13_accept(&channel, &io, &identity);
    struct tls13_server_params params;
    unsigned char secret[32] = {0};
    (void)tls13_server_parameters(data, size, &params);
    (void)tls13_authenticate(data, size, secret, "fixture.test", reject_cert, NULL);
#elif FUZZ_KIND == 2
    struct input in = {data, size};
    struct ssh_peer peer = {.io = {&in, read_bytes, discard, no_entropy}};
    struct ssh_fields fields;
    if (ssh_receive_step(&peer, &fields) == SSH_RECEIVE_MESSAGE) {
        (void)ssh_byte(&fields);
        (void)ssh_uint(&fields);
        (void)ssh_string(&fields);
    }
    (void)ssh_known_hosts(data, size, NULL, 0, NULL);
#elif FUZZ_KIND == 3
    struct dns_query query = {0};
    const unsigned char entropy[32] = {0x31, 0x13};
    assert(dns_begin(&query, "fixture.test", entropy) == BLOCK_OK);
    query.issued = query.written = true;
    (void)dns_receive_tcp(&query, data, size);
#elif FUZZ_KIND == 4
    firewall_clear();
    firewall_profile(true);
    (void)firewall_frame(UOS_FW_IN, data, size, 1);
    const uint8_t *frame = data;
    size_t bytes = size;
    (void)firewall_ingress(1, &frame, &bytes, 2);
#endif
    return 0;
}

#ifdef FUZZ_STANDALONE
#include <stdio.h>
#include <stdlib.h>
static uint32_t state = 512;
static uint32_t next_random(void)
{
    state ^= state << 13;
    state ^= state >> 17;
    state ^= state << 5;
    return state;
}

int main(int argc, char **argv)
{
    static uint8_t seed[1048576], input[1048576];
    if (argc < 3) { return 2; }
    unsigned runs = (unsigned)strtoul(argv[1], NULL, 10);
    if (!runs) { return 2; }
    for (int file = 2; file < argc; ++file) {
        FILE *stream = fopen(argv[file], "rb");
        if (!stream) { return 2; }
        size_t bytes = fread(seed, 1, sizeof(seed), stream);
        if (ferror(stream)) {
            fclose(stream);
            return 2;
        }
        fclose(stream);
        for (unsigned run = 0; run < runs / (unsigned)(argc - 2) + (file == 2 ? runs % (unsigned)(argc - 2) : 0);
             ++run) {
            memcpy(input, seed, bytes);
            size_t size = bytes;
            if (run && size) {
                unsigned changes = 1 + next_random() % 4;
                for (unsigned i = 0; i < changes; ++i) {
                    size_t offset = next_random() % size;
                    input[offset] ^= (uint8_t)(1u << (next_random() % 8));
                }
                if (!(run % 5)) { size = next_random() % size; }
                if (!(run % 7) && size < sizeof(input)) { input[size++] = (uint8_t)next_random(); }
            }
            printf("%s case=%u\n", argv[file], run);
            fflush(stdout);
            LLVMFuzzerTestOneInput(input, size);
        }
    }
    return 0;
}
#endif
