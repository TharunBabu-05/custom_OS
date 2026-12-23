#ifndef OUROS_VIRTIO_RNG_H
#define OUROS_VIRTIO_RNG_H
#include "block.h"
bool virtio_pci_rng_command(const char *, uintptr_t);
bool virtio_rng_ready(void);
enum block_result virtio_rng_read(void *, size_t);
#endif
