#ifndef OS_QEMU_PCI_H
#define OS_QEMU_PCI_H
#include "block.h"
#include "irq.h"

struct qemu_pci {
    uintptr_t config, mmio;
    size_t bar_size;
    unsigned ticket, bar_index;
    uint32_t bar, high;
    uint16_t command;
    bool wide;
};
unsigned qemu_pci_users(void);
unsigned qemu_pci_requester(uintptr_t config);
bool qemu_pci_command(const char *line, uintptr_t dtb);
struct pci_msix {
    uintptr_t config, table;
    uint32_t saved[4];
    uint16_t cap, control, irq;
    struct irq_worker_route route;
    struct irq_peripheral_route boot_route;
};
bool qemu_pci_msix_open(
    struct pci_msix *, const struct qemu_pci *, unsigned vector, const char *cpu, bool (*ack)(void *), void *);
bool qemu_pci_msix_close(struct pci_msix *, bool source_quiesced);
bool qemu_pci_msix_forget(struct pci_msix *);
bool qemu_pci_find(uintptr_t dtb, uint32_t class_code, uintptr_t *config);
bool qemu_pci_find_nth(uintptr_t dtb, uint32_t class_code, unsigned index, uintptr_t *config);
bool qemu_pci_find_id(uintptr_t dtb, uint32_t id, uintptr_t *config);
bool qemu_pci_open(struct qemu_pci *, const char *owner, uintptr_t config, uintptr_t mmio, size_t aperture);
bool qemu_pci_open_bar(
    struct qemu_pci *, const char *owner, uintptr_t config, uintptr_t mmio, size_t aperture, unsigned bar);
bool qemu_pci_close(struct qemu_pci *);
bool qemu_pci_removed(const struct qemu_pci *);
bool qemu_pci_forget(struct qemu_pci *);
#endif
