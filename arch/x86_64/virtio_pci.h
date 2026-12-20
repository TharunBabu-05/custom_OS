#ifndef OUROS_X86_VIRTIO_PCI_H
#define OUROS_X86_VIRTIO_PCI_H
#include "block.h"
void x86_pci_inventory(void (*emit)(const char *));
bool x86_virtio_blk_attach(struct block_device *device);
bool x86_virtio_net_start(void);
void x86_virtio_net_poll(uint64_t now_ms);
void x86_virtio_net_stop(void);
#endif
