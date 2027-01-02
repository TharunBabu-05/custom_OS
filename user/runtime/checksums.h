#ifndef OUROS_CHECKSUMS_H
#define OUROS_CHECKSUMS_H
/* cksum and sum (task 663): the POSIX cksum CRC (polynomial 0x04C11DB7,
 * with the length appended) and the BSD and System V sum algorithms. */
#include <stddef.h>
#include <stdint.h>

struct ck_state {
    uint32_t crc, bsd, sysv;
    uint64_t length;
};
void ck_init(struct ck_state *);
void ck_update(struct ck_state *, const void *data, size_t bytes);
uint32_t ck_posix(const struct ck_state *);
unsigned ck_bsd(const struct ck_state *); /* 16 bits; blocks of 1024 bytes */
unsigned ck_sysv(const struct ck_state *); /* 16 bits; blocks of 512 bytes */
#endif
