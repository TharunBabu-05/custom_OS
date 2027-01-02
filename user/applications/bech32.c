/* bech32 (task 696): Bech32, Bech32m, segwit addresses and Base58Check.
 *   bech32 encode [-m] HRP HEX     bytes as Bech32 (Bech32m with -m)
 *   bech32 decode STRING           "bech32|bech32m HRP HEX"
 *   bech32 segwit HRP VERSION HEX  the address of a witness program
 *   bech32 address HRP ADDRESS     the scriptPubKey of an address, in hex
 *   bech32 b58 | b58check HEX      Base58 or Base58Check of bytes
 *   bech32 unb58 | unb58check TEXT the bytes back, in hex
 * Invalid input exits 1 with a reason, a usage error 2. */
#include "bech32.h"
#include "libc.h"
#include "user.h"

static const char usage[] = "Usage: bech32 encode [-m] HRP HEX | decode STRING | segwit HRP VERSION HEX |\n"
                            "       address HRP ADDRESS | b58 HEX | b58check HEX | unb58 TEXT | unb58check TEXT\n";

static int hex_value(char c)
{
    if (c >= '0' && c <= '9') { return c - '0'; }
    c = (char)tolower((unsigned char)c);
    return c >= 'a' && c <= 'f' ? c - 'a' + 10 : -1;
}
static bool parse_hex(const char *text, uint8_t *out, size_t cap, size_t *bytes)
{
    size_t length = strlen(text);
    if (length % 2 || length / 2 > cap) { return false; }
    for (size_t i = 0; i < length; i += 2) {
        int high = hex_value(text[i]), low = hex_value(text[i + 1]);
        if (high < 0 || low < 0) { return false; }
        out[i / 2] = (uint8_t)(high << 4 | low);
    }
    *bytes = length / 2;
    return true;
}
static void print_hex(const uint8_t *data, size_t bytes)
{
    for (size_t i = 0; i < bytes; ++i) { printf("%02x", data[i]); }
}
static int fail(const char *reason)
{
    printf("bech32: %s\n", reason);
    return 1;
}

int app_main(void)
{
    static char args[8][512];
    static uint8_t bytes[BASE58_MAX + 4];
    static char text[1024];
    int64_t argc = uos_argc();
    if (argc < 2 || argc > 8) {
        uos_puts(usage);
        return 2;
    }
    for (unsigned i = 1; i < argc; ++i) {
        if (uos_arg(i, args[i], sizeof(args[i])) < 0) { return 2; }
    }
    const char *command = args[1];
    size_t n = 0;
    if (!strcmp(command, "encode") && (argc == 4 || (argc == 5 && !strcmp(args[2], "-m")))) {
        bool m = argc == 5;
        uint8_t values[BECH32_VALUES_MAX + 8];
        size_t count = 0;
        if (!parse_hex(args[argc - 1], bytes, sizeof(bytes), &n)) { return fail("bad hex"); }
        if (!bech32_convert_bits(values, &count, sizeof(values), 5, bytes, n, 8, true) ||
            !bech32_encode(text, sizeof(text), args[argc - 2], values, count, m ? BECH32_BECH32M : BECH32_BECH32)) {
            return fail("invalid HRP or longer than 90 characters");
        }
        printf("%s\n", text);
        return 0;
    }
    if (!strcmp(command, "decode") && argc == 3) {
        char hrp[BECH32_HRP_MAX + 1];
        uint8_t values[BECH32_VALUES_MAX];
        size_t count = 0;
        enum bech32_encoding encoding = bech32_decode(args[2], strlen(args[2]), hrp, values, &count);
        if (encoding == BECH32_NONE) { return fail("invalid Bech32 or Bech32m string"); }
        printf("%s %s%s", encoding == BECH32_BECH32M ? "bech32m" : "bech32", hrp, count ? " " : "");
        if (bech32_convert_bits(bytes, &n, sizeof(bytes), 8, values, count, 5, false)) {
            print_hex(bytes, n);
        } else {
            /* The values do not regroup into whole bytes: list them. */
            for (size_t i = 0; i < count; ++i) { printf("%s%u", i ? "," : "5bit:", values[i]); }
        }
        printf("\n");
        return 0;
    }
    if (!strcmp(command, "segwit") && argc == 5) {
        char *end;
        unsigned long version = strtoul(args[3], &end, 10);
        if (*end || !args[3][0] || !parse_hex(args[4], bytes, 40, &n)) { return fail("bad version or program"); }
        if (!segwit_encode(text, sizeof(text), args[2], (unsigned)version, bytes, n)) {
            return fail("invalid witness version, program length or HRP");
        }
        printf("%s\n", text);
        return 0;
    }
    if (!strcmp(command, "address") && argc == 4) {
        unsigned version;
        if (!segwit_decode(&version, bytes, &n, args[2], args[3])) { return fail("invalid segwit address"); }
        printf("%02x%02x", version ? version + 0x50 : 0, (unsigned)n);
        print_hex(bytes, n);
        printf("\n");
        return 0;
    }
    bool check = !strcmp(command, "b58check") || !strcmp(command, "unb58check");
    bool encode = !strcmp(command, "b58check") || !strcmp(command, "b58");
    if (encode && argc == 3) {
        if (!parse_hex(args[2], bytes, BASE58_MAX, &n)) { return fail("bad hex"); }
        if (!(check ? base58check_encode : base58_encode)(text, sizeof(text), bytes, n)) {
            return fail("payload too long");
        }
        printf("%s\n", text);
        return 0;
    }
    if ((!strcmp(command, "unb58check") || !strcmp(command, "unb58")) && argc == 3) {
        if (!(check ? base58check_decode : base58_decode)(bytes, &n, sizeof(bytes), args[2], strlen(args[2]))) {
            return fail(check ? "invalid Base58Check string or checksum" : "invalid Base58 string");
        }
        print_hex(bytes, n);
        printf("\n");
        return 0;
    }
    uos_puts(usage);
    return 2;
}
