#ifndef OS_VIRTIO_NET_H
#define OS_VIRTIO_NET_H
#include "block.h"
#include "user_abi.h"

bool qemu_network_command(const char *);
bool virtio_rng_ready(void);
enum block_result virtio_rng_read(void *,size_t);
int64_t qemu_ipv6_socket(uint64_t owner,unsigned,const struct uos_ipv6_peer *);
bool qemu_loopback_route(unsigned cpu);
#endif
