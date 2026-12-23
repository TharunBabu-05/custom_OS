#ifndef OS_SNTP_H
#define OS_SNTP_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

enum { SNTP_PACKET_BYTES = 48 };
bool sntp_request(uint8_t[SNTP_PACKET_BYTES], const uint8_t nonce[8]);
/* Resolve the NTP 32-bit seconds field to the single era in [2000,2100). */
bool sntp_reply(const void *, size_t, const uint8_t nonce[8], uint64_t *unix_seconds);
bool sntp_command(const char *);
#endif
