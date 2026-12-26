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

/* 64-bit NTP timestamps (task 591): seconds since 1900 and a 32-bit
 * fraction. Stamps below 2000 are read in the era after 2036. */
uint64_t ntp_stamp_from_ns(int64_t unix_ns);
int64_t ntp_stamp_to_ns(uint64_t stamp);
void ntp_put_stamp(uint8_t *at, uint64_t stamp);
/* A client request carrying origin as its transmit stamp. */
void ntp_request(uint8_t packet[SNTP_PACKET_BYTES], uint64_t origin);
/* The server's receive and transmit times from a reply that echoes origin. */
bool ntp_reply_times(const void *, size_t, uint64_t origin, int64_t *receive_ns, int64_t *transmit_ns);
#endif
