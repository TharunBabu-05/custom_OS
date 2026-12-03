#ifndef OS_QEMU_PCI_H
#define OS_QEMU_PCI_H
#include "block.h"

struct qemu_pci {
    uintptr_t config,mmio;
    unsigned ticket;
    uint32_t bar,high;
    uint16_t command;
    bool wide;
};
bool qemu_pci_find(uintptr_t dtb,uint32_t class_code,uintptr_t *config);
bool qemu_pci_open(struct qemu_pci *,const char *owner,uintptr_t config,uintptr_t mmio,size_t aperture);
bool qemu_pci_close(struct qemu_pci *);
#endif
