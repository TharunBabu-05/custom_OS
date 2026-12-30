#ifndef OUROS_OURHV_H
#define OUROS_OURHV_H
#include "ramfs.h"
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
void ourhv_init(unsigned long boot_el);
bool ourhv_available(void);
bool ourhv_command(const char *line);
enum fs_result ourhv_ioctl(uint64_t owner, unsigned request, void *data, size_t bytes);
void ourhv_close_owner(uint64_t owner);
void ourhv_nat_uplink(
    bool active, const uint8_t mac[6], const uint8_t ip[4], const uint8_t mask[4], const uint8_t gateway[4],
    const uint8_t dns[4]);
void ourhv_nat_observe(const uint8_t *frame, size_t bytes, uint64_t now_ms);
bool ourhv_nat_rx(const uint8_t *frame, size_t bytes, uint64_t now_ms);
bool ourhv_nat_tx_next(uint64_t now_ms, uint8_t *frame, size_t capacity, size_t *bytes);
bool ourhv_nat_poll_needed(void);
#endif
