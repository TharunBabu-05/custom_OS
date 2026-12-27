/* Host checks for the WireGuard protocol (task 589). The hex vectors come
 * from scripts/wireguard-reference.py, an independent Python implementation;
 * scripts/test-net-protocols.ps1 runs it with --check against this file. */
#include "blake2s.h"
#include "wireguard.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

static void pattern(uint8_t out[32], unsigned mul, unsigned add)
{
    for (unsigned i = 0; i < 32; ++i) { out[i] = (uint8_t)(i * mul + add); }
}
static void unhex(const char *hex, uint8_t *out, size_t bytes)
{
    assert(strlen(hex) == 2 * bytes);
    for (size_t i = 0; i < bytes; ++i) {
        unsigned value;
        assert(sscanf(hex + 2 * i, "%2x", &value) == 1);
        out[i] = (uint8_t)value;
    }
}
static void same(const uint8_t *got, const char *hex, size_t bytes)
{
    uint8_t want[WG_INITIATION_BYTES];
    unhex(hex, want, bytes);
    assert(!memcmp(got, want, bytes));
}

static const char initiator_public[] = "c8feca81be196cdf2cadeabf13c4903d7632dce4955aa68b6e5d9adef54e2616";
static const char responder_public[] = "04ba7d1c091c7e5b601df8fb00c83f11f4b56ffefe66c6cd3c914106e55bab6f";
static const char timestamp_hex[] = "400000006b36ec8a075bcd15";
static const char initiation_hex[] =
    "0100000044332211c25e8b84378b21071d603dfce3f947b162b6e715240344db0a18d99259a6de23d5e5952f60f0fd071e786ad035601210"
    "c52c6f99c8521f14c0bda3a5b4664ba0baa9ea83d713f0dab649a6b5a33ba76ae3ed496c17c751b3e7251bca4dab241a51566b08d5af68ff"
    "8297a18f93f19b2e115bb29671a3e3ad700f332200000000000000000000000000000000";
static const char response_hex[] =
    "0200000088776655443322112bf1f4eeb990acd148c3e20f0b87ae49bc8762313759b6a734bf73a88fa4497665788162ae57625f76070264"
    "37793101cd6062f1cd48a5d24aa459238bb3d19b00000000000000000000000000000000";
static const char data_initiator_hex[] =
    "04000000887766550000000000000000b5e41d9a08ab52a46b4480b7ab81b413c460b09b14d0a9a9e1f8e91c835bdc196a8243e0e7ccd201"
    "a15ffdd7f7b014d1";
static const char data_responder_hex[] =
    "04000000443322110100000000000000839633d64cef5b69d96cd3dc8560bf34265e52adc412db3710775ebc54f62bb2a27d7c7ca4124a0e"
    "56eedd75638e5ee1";

static void blake2s_vectors(void)
{
    uint8_t out[32], key[32], data[64];
    blake2s(out, 32, NULL, 0, "abc", 3);
    same(out, "508c5e8c327c14e2e1a72ba34eeb452f37458b209ed63a294d999b4c86675982", 32);
    for (unsigned i = 0; i < 32; ++i) { key[i] = (uint8_t)i; }
    for (unsigned i = 0; i < 64; ++i) { data[i] = (uint8_t)i; }
    blake2s(out, 32, key, 32, data, 0); /* RFC 7693 keyed KAT, empty input */
    same(out, "48a8997da407876b3d79c0d92325ad3b89cbb754d86ab71aee047ad345fd2c49", 32);
    struct blake2s s; /* streaming in odd pieces matches one call */
    uint8_t whole[32];
    blake2s(whole, 32, key, 32, data, 64);
    blake2s_init(&s, 32, key, 32);
    blake2s_update(&s, data, 1);
    blake2s_update(&s, data + 1, 62);
    blake2s_update(&s, data + 63, 1);
    blake2s_final(&s, out);
    assert(!memcmp(out, whole, 32));
}

int main(void)
{
    blake2s_vectors();
    uint8_t i_static[32], r_static[32], i_eph[32], r_eph[32], psk[32], key[32];
    pattern(i_static, 7, 1);
    pattern(r_static, 11, 3);
    pattern(i_eph, 13, 5);
    pattern(r_eph, 17, 9);
    pattern(psk, 19, 2);
    wg_public_key(i_static, key);
    same(key, initiator_public, 32);
    uint8_t i_public[32], r_public[32];
    memcpy(i_public, key, 32);
    wg_public_key(r_static, r_public);
    same(r_public, responder_public, 32);

    uint8_t stamp[12];
    wg_tai64n(1798761600, 123456789, stamp);
    same(stamp, timestamp_hex, 12);

    struct wg_static initiator, responder;
    assert(wg_static_init(&initiator, i_static, r_public, psk));
    assert(wg_static_init(&responder, r_static, i_public, psk));
    struct wg_handshake ih = {0}, rh = {0};
    uint8_t initiation[WG_INITIATION_BYTES], response[WG_RESPONSE_BYTES];
    assert(wg_initiation_create(&initiator, &ih, 0x11223344u, i_eph, stamp, initiation));
    same(initiation, initiation_hex, WG_INITIATION_BYTES);

    uint8_t bad[WG_INITIATION_BYTES];
    memcpy(bad, initiation, sizeof(bad));
    bad[50] ^= 1; /* a changed static key fails mac1 */
    assert(!wg_initiation_consume(&responder, &rh, bad));
    assert(wg_initiation_consume(&responder, &rh, initiation));
    assert(rh.remote_index == 0x11223344u && !rh.initiator);
    struct wg_handshake replay = rh;
    assert(!wg_initiation_consume(&responder, &replay, initiation)); /* same timestamp again */

    struct wg_static stranger; /* the right responder key but an unknown initiator */
    uint8_t other[32];
    pattern(other, 23, 4);
    uint8_t other_public[32];
    wg_public_key(other, other_public);
    assert(wg_static_init(&stranger, r_static, other_public, psk));
    struct wg_handshake sh = {0};
    assert(!wg_initiation_consume(&stranger, &sh, initiation));

    assert(wg_response_create(&responder, &rh, 0x55667788u, r_eph, response));
    same(response, response_hex, WG_RESPONSE_BYTES);
    uint8_t bad_response[WG_RESPONSE_BYTES];
    memcpy(bad_response, response, sizeof(bad_response));
    bad_response[20] ^= 1;
    struct wg_handshake ih_copy = ih;
    assert(!wg_response_consume(&initiator, &ih_copy, bad_response));
    struct wg_static wrong_psk = initiator; /* a different preshared key fails the empty AEAD */
    wrong_psk.psk[0] ^= 1;
    ih_copy = ih;
    assert(!wg_response_consume(&wrong_psk, &ih_copy, response));
    assert(wg_response_consume(&initiator, &ih, response));

    struct wg_session is, rs;
    wg_session_derive(&ih, &is);
    wg_session_derive(&rh, &rs);
    assert(is.local_index == 0x11223344u && is.remote_index == 0x55667788u);
    assert(rs.local_index == 0x55667788u && rs.remote_index == 0x11223344u);
    assert(!memcmp(rh.last_timestamp, stamp, 12)); /* kept for the next initiation */

    const uint8_t packet[] = "OurOS WireGuard test";
    uint8_t message[256], *opened;
    size_t opened_bytes;
    size_t n = wg_data_seal(&is, packet, 20, message);
    assert(n == 16 + 32 + 16);
    same(message, data_initiator_hex, n);
    assert(wg_data_open(&rs, message, n, &opened, &opened_bytes) && opened_bytes == 32);
    assert(!memcmp(opened, packet, 20));
    n = wg_data_seal(&is, packet, 20, message);
    uint8_t copy[256];
    memcpy(copy, message, n);
    assert(wg_data_open(&rs, message, n, &opened, &opened_bytes));
    assert(!wg_data_open(&rs, copy, n, &opened, &opened_bytes)); /* a replay */

    uint8_t first[256];
    size_t first_bytes = wg_data_seal(&rs, packet, 20, first); /* responder counter 0 */
    n = wg_data_seal(&rs, packet, 20, message); /* counter 1 */
    same(message, data_responder_hex, n);
    assert(wg_data_open(&is, message, n, &opened, &opened_bytes)); /* out of order is fine */
    assert(wg_data_open(&is, first, first_bytes, &opened, &opened_bytes));

    n = wg_data_seal(&is, packet, 20, message);
    message[n - 1] ^= 1;
    assert(!wg_data_open(&rs, message, n, &opened, &opened_bytes)); /* a forged tag */
    n = wg_data_seal(&is, NULL, 0, message); /* a keepalive */
    assert(n == 32 && wg_data_open(&rs, message, n, &opened, &opened_bytes) && opened_bytes == 0);

    /* The replay window: jump ahead, then old counters inside and outside it. */
    struct wg_session window = rs;
    uint8_t late[256];
    for (uint64_t counter = 3; counter < 3000; ++counter) {
        is.send_counter = counter;
        n = wg_data_seal(&is, packet, 20, message);
        if (counter == 1500) { memcpy(late, message, n); }
        if (counter == 10) { memcpy(copy, message, n); }
        if (counter == 2999) { assert(wg_data_open(&window, message, n, &opened, &opened_bytes)); }
    }
    assert(wg_data_open(&window, late, n, &opened, &opened_bytes)); /* 1499 behind: inside */
    assert(!wg_data_open(&window, late, n, &opened, &opened_bytes)); /* and only once */
    assert(!wg_data_open(&window, copy, n, &opened, &opened_bytes)); /* 2989 behind: too old */
    is.send_counter = UINT64_MAX >> 4;
    assert(!wg_data_seal(&is, packet, 20, message)); /* the counter is exhausted */

    puts("PASS: WireGuard handshake, transport and replay window match the reference");
    return 0;
}
