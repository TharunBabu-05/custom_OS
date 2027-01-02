/* uhmac [-a sha256|sha384|sha512] -k KEY|-x HEXKEY [FILE...]
 * uhmac hkdf [-a sha256|sha384|sha512] IKM SALT INFO BYTES  (task 679)
 * The first form prints "HEX  NAME" HMACs of files (standard input by
 * default) with a text or hex key. The second prints BYTES of RFC 5869 HKDF
 * output in hex; IKM, SALT and INFO are hex, and '' is empty. */
#include "app_args.h"
#include "file_input.h"
#include "hmac.h"
#include "libc.h"
#include "text_io.h"

enum { OKM_MAX = 255 * 64 };

static int usage(void)
{
    uos_puts(
        "Usage: uhmac [-a sha256|sha384|sha512] -k KEY|-x HEXKEY [FILE...]\n"
        "       uhmac hkdf [-a sha256|sha384|sha512] IKM SALT INFO BYTES\n");
    return 2;
}

static int hexval(char c)
{
    return c >= '0' && c <= '9' ? c - '0'
        : c >= 'a' && c <= 'f'  ? c - 'a' + 10
        : c >= 'A' && c <= 'F'  ? c - 'A' + 10
                                : -1;
}

/* Decodes argument at into out; returns the byte count or -1. */
static int64_t hex_arg(unsigned at, uint8_t *out)
{
    char text[APP_ARG_BYTES];
    int64_t n = uos_arg(at, text, sizeof(text));
    if (n < 0 || n % 2) { return -1; }
    for (int64_t i = 0; i < n; i += 2) {
        int high = hexval(text[i]), low = hexval(text[i + 1]);
        if (high < 0 || low < 0) { return -1; }
        out[i / 2] = (uint8_t)(high << 4 | low);
    }
    return n / 2;
}

static bool write_hex(const uint8_t *data, size_t bytes)
{
    char hex[128];
    while (bytes) {
        size_t take = bytes < 64 ? bytes : 64;
        for (size_t i = 0; i < take; ++i) {
            hex[2 * i] = "0123456789abcdef"[data[i] >> 4];
            hex[2 * i + 1] = "0123456789abcdef"[data[i] & 15];
        }
        if (!text_write(hex, 2 * take)) { return false; }
        data += take;
        bytes -= take;
    }
    return true;
}

static bool mac_of(const char *path, enum hmac_hash hash, const uint8_t *key, size_t key_bytes, uint8_t *out)
{
    int64_t input = file_input_open(path);
    if (input < 0) { return false; }
    struct hmac s;
    hmac_init(&s, hash, key, key_bytes);
    unsigned char chunk[TEXT_IO_BYTES];
    for (int64_t n; (n = file_input_read(input, chunk, sizeof(chunk))) != 0;) {
        if (n < 0) { return file_input_finish(input, 1) && false; }
        hmac_update(&s, chunk, (size_t)n);
    }
    hmac_final(&s, out);
    return !file_input_finish(input, 0);
}

static int hkdf_main(unsigned at, int64_t argc, enum hmac_hash hash)
{
    static uint8_t ikm[APP_ARG_BYTES / 2], salt[APP_ARG_BYTES / 2], info[APP_ARG_BYTES / 2], okm[OKM_MAX];
    char text[16];
    unsigned bytes;
    if (argc != at + 4 || uos_arg(at + 3, text, sizeof(text)) <= 0 || !app_args_uint(text, OKM_MAX, &bytes)) {
        return usage();
    }
    int64_t ikm_bytes = hex_arg(at, ikm), salt_bytes = hex_arg(at + 1, salt), info_bytes = hex_arg(at + 2, info);
    if (ikm_bytes < 0 || salt_bytes < 0 || info_bytes < 0) {
        uos_puts("uhmac: IKM, SALT and INFO must be hex\n");
        return 2;
    }
    if (!bytes || bytes > 255 * hmac_size(hash)) {
        printf("uhmac: BYTES must be 1 to %u for this hash\n", (unsigned)(255 * hmac_size(hash)));
        return 2;
    }
    if (!hkdf(hash, salt, (size_t)salt_bytes, ikm, (size_t)ikm_bytes, info, (size_t)info_bytes, okm, bytes)) {
        uos_puts("uhmac: HKDF failed\n");
        return 1;
    }
    return write_hex(okm, bytes) && text_write("\n", 1) ? 0 : 1;
}

int app_main(void)
{
    int64_t argc = uos_argc();
    unsigned at = 1;
    char arg[APP_ARG_BYTES];
    bool derive = argc > 1 && uos_arg(1, arg, sizeof(arg)) > 0 && !strcmp(arg, "hkdf");
    if (derive) { ++at; }
    enum hmac_hash hash = HMAC_SHA256;
    /* On the stack: the kernel copies arguments only into mapped pages. */
    uint8_t key[APP_ARG_BYTES];
    int64_t key_bytes = -1;
    for (; at < argc; ++at) {
        if (uos_arg(at, arg, sizeof(arg)) < 2 || arg[0] != '-') { break; }
        if (!strcmp(arg, "-a") && at + 1 < argc && uos_arg(++at, arg, sizeof(arg)) > 0) {
            if (!strcmp(arg, "sha256")) {
                hash = HMAC_SHA256;
            } else if (!strcmp(arg, "sha384")) {
                hash = HMAC_SHA384;
            } else if (!strcmp(arg, "sha512")) {
                hash = HMAC_SHA512;
            } else {
                return usage();
            }
        } else if (!derive && !strcmp(arg, "-k") && at + 1 < argc) {
            key_bytes = uos_arg(++at, (char *)key, sizeof(key));
        } else if (!derive && !strcmp(arg, "-x") && at + 1 < argc) {
            if ((key_bytes = hex_arg(++at, key)) < 0) {
                uos_puts("uhmac: HEXKEY must be hex\n");
                return 2;
            }
        } else {
            return usage();
        }
    }
    if (derive) { return hkdf_main(at, argc, hash); }
    if (key_bytes < 0) { return usage(); }
    uint8_t mac[HMAC_MAX_BYTES];
    int result = 0;
    for (unsigned i = at < argc ? at : 0; i < (at < argc ? (unsigned)argc : 1u); ++i) {
        if (i && uos_arg(i, arg, sizeof(arg)) <= 0) { return 2; }
        const char *name = i ? arg : "-";
        if (!mac_of(name, hash, key, (size_t)key_bytes, mac)) {
            printf("uhmac: %s: cannot read\n", name);
            result = 1;
        } else if (!write_hex(mac, hmac_size(hash)) || !text_write("  ", 2) || !text_write(name, strlen(name)) ||
                   !text_write("\n", 1)) {
            return 1;
        }
    }
    return result;
}
