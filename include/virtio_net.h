#ifndef OS_VIRTIO_NET_H
#define OS_VIRTIO_NET_H
#include "block.h"
#include "user_abi.h"

bool qemu_network_command(const char *);
bool qemu_ipv6_bindable(const uint8_t *address);
int64_t qemu_ipv6_socket(uint64_t owner, unsigned, const struct uos_ipv6_peer *);
bool qemu_loopback_route(unsigned cpu);
#endif
