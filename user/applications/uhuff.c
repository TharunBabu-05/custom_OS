/* uhuff [-d | -t | -s] FILE [OUT] (task 704): canonical Huffman coding.
 *   uhuff FILE [OUT]     compresses FILE (read twice: counts, then codes)
 *   uhuff -d FILE [OUT]  decompresses FILE ('-' for standard input)
 *   uhuff -t FILE        checks a compressed file, CRC included
 *   uhuff -s FILE        prints the entropy of FILE, the code's bits per
 *                        byte and the compressed size, without compressing
 * Output goes to OUT, or to standard output. The format is described in
 * user/runtime/huffman.h. Exit status: 0 on success, 1 for a bad
 * compressed file or an I/O error, 2 for usage. */
#include "huffman.h"
#include "libc.h"
#include "text_io.h"

static int64_t output; /* 0: standard output */

static bool write_out(void *context, const void *data, size_t bytes)
{
    (void)context;
    if (!output) { return text_write(data, bytes); }
    for (const unsigned char *p = data; bytes;) {
        size_t chunk = bytes < TEXT_IO_BYTES ? bytes : TEXT_IO_BYTES;
        if (uos_write_file((uint64_t)output, p, chunk) != (int64_t)chunk) { return false; }
        p += chunk;
        bytes -= chunk;
    }
    return true;
}

static int usage(void)
{
    uos_puts("Usage: uhuff [-d | -t | -s] FILE [OUT]\n");
    return 2;
}

/* Reads FILE in pieces; each piece goes to feed. */
typedef bool (*piece_fn)(void *context, const unsigned char *data, size_t bytes);
static bool read_all(const char *path, piece_fn feed, void *context)
{
    int64_t input = file_input_open(path);
    if (input < 0) {
        printf("uhuff: %s: cannot open\n", path);
        return false;
    }
    unsigned char chunk[TEXT_IO_BYTES];
    int64_t n;
    bool ok = true;
    while (ok && (n = file_input_read(input, chunk, sizeof(chunk))) > 0) { ok = feed(context, chunk, (size_t)n); }
    if (ok && n < 0) {
        printf("uhuff: %s: read failed\n", path);
        ok = false;
    }
    return file_input_finish(input, ok ? 0 : 1) == 0 && ok;
}

struct census {
    uint64_t freq[HF_SYMBOLS], size;
    uint32_t crc;
};
static bool count_piece(void *context, const unsigned char *data, size_t bytes)
{
    struct census *c = context;
    hf_count(c->freq, data, bytes);
    c->crc = hf_crc32(c->crc, data, bytes);
    c->size += bytes;
    return true;
}

static struct hf_encoder encoder;
static bool encode_piece(void *context, const unsigned char *data, size_t bytes)
{
    (void)context;
    return hf_encode(&encoder, data, bytes);
}

static struct hf_decoder decoder;
static bool decode_piece(void *context, const unsigned char *data, size_t bytes)
{ return hf_decode(&decoder, data, bytes, context ? write_out : NULL, NULL) == HF_OK; }

static void print_milli(const char *label, uint64_t milli, const char *unit)
{ printf("%s %llu.%03llu %s\n", label, (unsigned long long)(milli / 1000), (unsigned long long)(milli % 1000), unit); }

int app_main(void)
{
    int64_t argc = uos_argc();
    unsigned at = 1;
    char mode = 'c', arg[8];
    if (at < argc && uos_arg(at, arg, sizeof(arg)) == 2 && arg[0] == '-') {
        if (arg[1] != 'd' && arg[1] != 't' && arg[1] != 's') { return usage(); }
        mode = arg[1];
        ++at;
    }
    unsigned extra = mode == 'c' || mode == 'd' ? 1 : 0;
    if (at >= argc || argc - at > 1 + extra) { return usage(); }
    static char path[256], out_path[256];
    if (uos_arg(at, path, sizeof(path)) <= 0 || (at + 1 < argc && uos_arg(at + 1, out_path, sizeof(out_path)) <= 0)) {
        return usage();
    }
    static struct census census;
    if (mode == 'c' || mode == 's') {
        if (!strcmp(path, "-")) {
            uos_puts("uhuff: compression reads FILE twice, so it cannot be standard input\n");
            return 2;
        }
        if (!read_all(path, count_piece, &census)) { return 1; }
    }
    uint8_t length[HF_SYMBOLS];
    hf_lengths(census.freq, length);
    if (mode == 's') {
        unsigned symbols = 0;
        for (unsigned s = 0; s < HF_SYMBOLS; ++s) { symbols += census.freq[s] != 0; }
        uint64_t bits = hf_code_bits(census.freq, length), entropy = hf_entropy_q20(census.freq);
        printf("bytes %llu\nsymbols %u\n", (unsigned long long)census.size, symbols);
        print_milli("entropy", (entropy * 1000 + (1u << 19)) >> 20, "bits per byte");
        print_milli("code", census.size ? (bits * 1000 + census.size / 2) / census.size : 0, "bits per byte");
        printf("compressed %llu bytes\n", (unsigned long long)hf_compressed_size(census.freq, length));
        return 0;
    }
    if (mode != 't' && out_path[0]) {
        output = uos_open(out_path, UOS_WRITE | UOS_CREATE | UOS_TRUNC);
        if (output < 0) {
            printf("uhuff: %s: cannot create\n", out_path);
            return 1;
        }
    }
    bool ok;
    if (mode == 'c') {
        ok = hf_encode_begin(&encoder, length, census.size, census.crc, write_out, NULL) &&
            read_all(path, encode_piece, NULL) && hf_encode_end(&encoder);
        if (!ok) { printf("uhuff: %s: compression failed (did the file change?)\n", path); }
    } else {
        hf_decode_init(&decoder);
        ok = read_all(path, decode_piece, mode == 'd' ? &decoder : NULL) &&
            hf_decode_end(&decoder, mode == 'd' ? write_out : NULL, NULL) == HF_OK;
        if (decoder.status) { printf("uhuff: %s: %s\n", path, hf_status_text(decoder.status)); }
        if (ok && mode == 't') { printf("%s: OK\n", path); }
    }
    if (output > 0) {
        if (uos_close((uint64_t)output)) { ok = false; }
        if (!ok) { (void)uos_remove(out_path, 0); }
    }
    return ok ? 0 : 1;
}
