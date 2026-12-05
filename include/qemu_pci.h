#ifndef OS_QEMU_PCI_H
#define OS_QEMU_PCI_H
#include "block.h"

struct qemu_pci {
    uintptr_t config,mmio;
    size_t bar_size;
    unsigned ticket,bar_index;
    uint32_t bar,high;
    uint16_t command;
    bool wide;
};
bool qemu_pci_find(uintptr_t dtb,uint32_t class_code,uintptr_t *config);
bool qemu_pci_find_nth(uintptr_t dtb,uint32_t class_code,unsigned index,uintptr_t *config);
bool qemu_pci_find_id(uintptr_t dtb,uint32_t id,uintptr_t *config);
bool qemu_pci_open(struct qemu_pci *,const char *owner,uintptr_t config,uintptr_t mmio,size_t aperture);
bool qemu_pci_open_bar(struct qemu_pci *,const char *owner,uintptr_t config,uintptr_t mmio,size_t aperture,unsigned bar);
bool qemu_pci_close(struct qemu_pci *);
#endif
