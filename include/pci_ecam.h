#ifndef OUROS_PCI_ECAM_H
#define OUROS_PCI_ECAM_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

struct pci_ecam {
    uint64_t base, mmio, mmio_bytes;
    unsigned first, last;
    uint16_t segment;
    uint64_t mmio64, mmio64_bytes;
};
enum { PCI_ECAM_ROOT_LIMIT = 8 };
struct pci_ecam_roots {
    struct pci_ecam root[PCI_ECAM_ROOT_LIMIT];
    size_t count;
};
struct pci_function {
    uintptr_t config;
    uint16_t id, vendor, requester;
    uint32_t class_code;
    uint8_t header;
    uint16_t segment;
};
struct pci_bar {
    uint64_t address, size;
    uint32_t low, high;
    bool wide, io, prefetch;
};
typedef bool (*pci_visit)(const struct pci_function *, void *);
bool pci_ecam_roots_dt(uintptr_t dtb, struct pci_ecam_roots *);
bool pci_ecam_add_root(struct pci_ecam_roots *, const struct pci_ecam *);
bool pci_ecam_walk(const struct pci_ecam *, bool assign, pci_visit, void *);
bool pci_ecam_window(const struct pci_ecam *, uintptr_t config, bool wide, uint64_t *, uint64_t *);
unsigned pci_ecam_requester(const struct pci_ecam *, uintptr_t config);
uint32_t pci_config_read(uintptr_t, unsigned);
void pci_config_write(uintptr_t, unsigned, uint32_t);
void pci_config_write16(uintptr_t, unsigned, uint16_t);
unsigned pci_find_capability(uintptr_t, unsigned id);
bool pci_probe_bar(uintptr_t, unsigned, struct pci_bar *);
struct pci_msi {
    uintptr_t config;
    unsigned cap, data_offset, mask_offset;
    uint32_t low, high, mask;
    uint16_t control, data;
};
bool pci_msi_prepare(uintptr_t, struct pci_msi *);
bool pci_msi_enable(const struct pci_msi *, uint64_t address, uint16_t data);
bool pci_msi_restore(const struct pci_msi *);
#endif
