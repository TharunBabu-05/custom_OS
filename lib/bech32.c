/* Bech32 and Bech32m (BIP-173, BIP-350), segwit addresses and Base58Check
 * (task 696). */
#include "bech32.h"
#include "sha256.h"

static const char charset[] = "qpzry9x8gf2tvdw0s3jn54khce6mua7l";
static const char alphabet[] = "123456789ABCDEFGHJKLMNPQRSTUVWXYZabcdefghijkmnopqrstuvwxyz";

static uint32_t polymod_step(uint32_t check, unsigned value)
{
    static const uint32_t generator[5] = {0x3b6a57b2, 0x26508e6d, 0x1ea119fa, 0x3d4233dd, 0x2a1462b3};
    uint32_t top = check >> 25;
    check = ((check & 0x1ffffff) << 5) ^ value;
    for (unsigned i = 0; i < 5; ++i) {
        if ((top >> i) & 1) { check ^= generator[i]; }
    }
    return check;
}
static uint32_t polymod_hrp(const char *hrp, size_t length)
{
    uint32_t check = 1;
    for (size_t i = 0; i < length; ++i) { check = polymod_step(check, (unsigned char)hrp[i] >> 5); }
    check = polymod_step(check, 0);
    for (size_t i = 0; i < length; ++i) { check = polymod_step(check, (unsigned char)hrp[i] & 31); }
    return check;
}
static uint32_t constant(enum bech32_encoding encoding) { return encoding == BECH32_BECH32M ? 0x2bc830a3 : 1; }
static size_t text_length(const char *text, size_t cap)
{
    size_t n = 0;
    while (n < cap && text[n]) { ++n; }
    return n;
}
static char lower_case(char c) { return (char)(c >= 'A' && c <= 'Z' ? c + 32 : c); }

bool bech32_encode(
    char *out, size_t cap, const char *hrp, const uint8_t *values, size_t count, enum bech32_encoding encoding)
{
    size_t hrp_length = text_length(hrp, BECH32_MAX + 1);
    if (encoding == BECH32_NONE || !hrp_length || hrp_length + 7 + count > BECH32_MAX || hrp_length + 8 + count > cap) {
        return false;
    }
    char lower[BECH32_HRP_MAX];
    for (size_t i = 0; i < hrp_length; ++i) {
        unsigned char c = (unsigned char)hrp[i];
        if (c < 33 || c > 126) { return false; }
        lower[i] = lower_case((char)c);
    }
    uint32_t check = polymod_hrp(lower, hrp_length);
    size_t at = 0;
    for (size_t i = 0; i < hrp_length; ++i) { out[at++] = lower[i]; }
    out[at++] = '1';
    for (size_t i = 0; i < count; ++i) {
        if (values[i] > 31) { return false; }
        check = polymod_step(check, values[i]);
        out[at++] = charset[values[i]];
    }
    for (unsigned i = 0; i < 6; ++i) { check = polymod_step(check, 0); }
    check ^= constant(encoding);
    for (unsigned i = 0; i < 6; ++i) { out[at++] = charset[(check >> (5 * (5 - i))) & 31]; }
    out[at] = 0;
    return true;
}

enum bech32_encoding bech32_decode(const char *text, size_t length, char *hrp, uint8_t *values, size_t *count)
{
    bool lower = false, upper = false;
    size_t separator = length;
    if (length > BECH32_MAX) { return BECH32_NONE; }
    for (size_t i = 0; i < length; ++i) {
        unsigned char c = (unsigned char)text[i];
        if (c < 33 || c > 126) { return BECH32_NONE; }
        lower |= c >= 'a' && c <= 'z';
        upper |= c >= 'A' && c <= 'Z';
        if (c == '1') { separator = i; }
    }
    /* A non-empty HRP and at least the six checksum characters after the last '1'. */
    if ((lower && upper) || separator == length || separator < 1 || separator + 7 > length) { return BECH32_NONE; }
    for (size_t i = 0; i < separator; ++i) { hrp[i] = lower_case(text[i]); }
    hrp[separator] = 0;
    uint32_t check = polymod_hrp(hrp, separator);
    size_t n = 0;
    for (size_t i = separator + 1; i < length; ++i) {
        char c = lower_case(text[i]);
        unsigned value = 0;
        while (value < 32 && charset[value] != c) { ++value; }
        if (value == 32) { return BECH32_NONE; }
        check = polymod_step(check, value);
        if (i + 6 < length) { values[n++] = (uint8_t)value; }
    }
    *count = n;
    if (check == constant(BECH32_BECH32)) { return BECH32_BECH32; }
    if (check == constant(BECH32_BECH32M)) { return BECH32_BECH32M; }
    return BECH32_NONE;
}

bool bech32_convert_bits(
    uint8_t *out, size_t *out_count, size_t cap, unsigned to_bits, const uint8_t *in, size_t in_count,
    unsigned from_bits, bool pad)
{
    uint32_t accumulator = 0, max_value = (1u << to_bits) - 1, max_accumulator = (1u << (from_bits + to_bits - 1)) - 1;
    unsigned bits = 0;
    size_t n = 0;
    for (size_t i = 0; i < in_count; ++i) {
        if (in[i] >> from_bits) { return false; }
        accumulator = ((accumulator << from_bits) | in[i]) & max_accumulator;
        bits += from_bits;
        while (bits >= to_bits) {
            bits -= to_bits;
            if (n == cap) { return false; }
            out[n++] = (uint8_t)((accumulator >> bits) & max_value);
        }
    }
    if (pad) {
        if (bits) {
            if (n == cap) { return false; }
            out[n++] = (uint8_t)((accumulator << (to_bits - bits)) & max_value);
        }
    } else if (bits >= from_bits || ((accumulator << (to_bits - bits)) & max_value)) {
        return false;
    }
    *out_count = n;
    return true;
}

static bool program_valid(unsigned version, size_t length)
{ return version <= 16 && length >= 2 && length <= 40 && (version || length == 20 || length == 32); }

bool segwit_encode(char *out, size_t cap, const char *hrp, unsigned version, const uint8_t *program, size_t length)
{
    uint8_t values[1 + 64];
    size_t count = 0;
    if (!program_valid(version, length) ||
        !bech32_convert_bits(values + 1, &count, sizeof(values) - 1, 5, program, length, 8, true)) {
        return false;
    }
    values[0] = (uint8_t)version;
    return bech32_encode(out, cap, hrp, values, count + 1, version ? BECH32_BECH32M : BECH32_BECH32);
}

bool segwit_decode(unsigned *version, uint8_t program[40], size_t *length, const char *hrp, const char *address)
{
    char got[BECH32_HRP_MAX + 1];
    uint8_t values[BECH32_VALUES_MAX];
    size_t count = 0;
    enum bech32_encoding encoding = bech32_decode(address, text_length(address, BECH32_MAX + 1), got, values, &count);
    if (encoding == BECH32_NONE || count < 1 || values[0] > 16) { return false; }
    for (size_t i = 0;; ++i) {
        if (lower_case(hrp[i]) != got[i]) { return false; }
        if (!got[i]) { break; }
    }
    size_t n = 0;
    if (!bech32_convert_bits(program, &n, 40, 8, values + 1, count - 1, 5, false) || !program_valid(values[0], n) ||
        encoding != (values[0] ? BECH32_BECH32M : BECH32_BECH32)) {
        return false;
    }
    *version = values[0];
    *length = n;
    return true;
}

static bool encode58(char *out, size_t cap, const uint8_t *data, size_t bytes)
{
    size_t zeros = 0;
    while (zeros < bytes && !data[zeros]) { ++zeros; }
    /* log(256) / log(58) is under 1.38: the digits are built big-endian in out itself. */
    size_t size = (bytes - zeros) * 138 / 100 + 1;
    if (zeros + size + 1 > cap) { return false; }
    uint8_t *digits = (uint8_t *)out + zeros;
    for (size_t i = 0; i < size; ++i) { digits[i] = 0; }
    size_t used = 0;
    for (size_t i = zeros; i < bytes; ++i) {
        unsigned carry = data[i];
        size_t done = 0;
        for (size_t at = size; at-- > 0 && (carry || done < used); ++done) {
            carry += 256u * digits[at];
            digits[at] = (uint8_t)(carry % 58);
            carry /= 58;
        }
        used = done;
    }
    size_t first = size - used;
    while (first < size && !digits[first]) { ++first; }
    for (size_t i = 0; i < zeros; ++i) { out[i] = '1'; }
    /* Writing at n never passes the digit read at zeros + i. */
    size_t n = zeros;
    for (size_t i = first; i < size; ++i) { out[n++] = alphabet[digits[i]]; }
    out[n] = 0;
    return true;
}

static bool decode58(uint8_t *out, size_t *bytes, size_t cap, const char *text, size_t length, size_t limit)
{
    size_t zeros = 0;
    while (zeros < length && text[zeros] == '1') { ++zeros; }
    if (zeros > limit || length - zeros > 2 * limit) { return false; }
    /* log(58) / log(256) is under 0.733. */
    size_t size = (length - zeros) * 733 / 1000 + 1;
    if (zeros + size > cap) { return false; }
    uint8_t *digits = out + zeros;
    for (size_t i = 0; i < size; ++i) { digits[i] = 0; }
    size_t used = 0;
    for (size_t i = zeros; i < length; ++i) {
        unsigned carry = 0;
        while (carry < 58 && alphabet[carry] != text[i]) { ++carry; }
        if (carry == 58) { return false; }
        size_t done = 0;
        for (size_t at = size; at-- > 0 && (carry || done < used); ++done) {
            carry += 58u * digits[at];
            digits[at] = (uint8_t)carry;
            carry >>= 8;
        }
        used = done;
    }
    size_t first = size - used;
    while (first < size && !digits[first]) { ++first; }
    for (size_t i = 0; i < zeros; ++i) { out[i] = 0; }
    size_t n = zeros;
    for (size_t i = first; i < size; ++i) { out[n++] = digits[i]; }
    if (n > limit) { return false; }
    *bytes = n;
    return true;
}

bool base58_encode(char *out, size_t cap, const uint8_t *data, size_t bytes)
{ return bytes <= BASE58_MAX && encode58(out, cap, data, bytes); }
bool base58_decode(uint8_t *out, size_t *bytes, size_t cap, const char *text, size_t length)
{ return decode58(out, bytes, cap, text, length, BASE58_MAX); }

static void checksum(const uint8_t *data, size_t bytes, uint8_t sum[32])
{
    struct sha256 hash;
    sha256_init(&hash);
    sha256_update(&hash, data, bytes);
    sha256_final(&hash, sum);
    sha256_init(&hash);
    sha256_update(&hash, sum, 32);
    sha256_final(&hash, sum);
}

bool base58check_encode(char *out, size_t cap, const uint8_t *payload, size_t bytes)
{
    uint8_t data[BASE58_MAX + 4], sum[32];
    if (bytes > BASE58_MAX) { return false; }
    for (size_t i = 0; i < bytes; ++i) { data[i] = payload[i]; }
    checksum(payload, bytes, sum);
    for (unsigned i = 0; i < 4; ++i) { data[bytes + i] = sum[i]; }
    return encode58(out, cap, data, bytes + 4);
}

bool base58check_decode(uint8_t *out, size_t *bytes, size_t cap, const char *text, size_t length)
{
    uint8_t sum[32];
    size_t n = 0;
    if (!decode58(out, &n, cap, text, length, BASE58_MAX + 4) || n < 4) { return false; }
    checksum(out, n - 4, sum);
    for (unsigned i = 0; i < 4; ++i) {
        if (out[n - 4 + i] != sum[i]) { return false; }
    }
    *bytes = n - 4;
    return true;
}
