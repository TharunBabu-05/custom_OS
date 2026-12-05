#ifndef OUROS_PCI_ECAM_H
#define OUROS_PCI_ECAM_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

struct pci_ecam {
    uint64_t base,mmio,mmio_bytes;
    unsigned first,last;
};
struct pci_function {
    uintptr_t config;
    uint16_t id,vendor,requester;
    uint32_t class_code;
    uint8_t header;
};
struct pci_bar { uint64_t address,size;uint32_t low,high;bool wide,io,prefetch; };
typedef bool (*pci_visit)(const struct pci_function *,void *);
bool pci_ecam_read_dt(uintptr_t dtb,struct pci_ecam *);
bool pci_ecam_walk(const struct pci_ecam *,bool assign,pci_visit,void *);
bool pci_ecam_window(const struct pci_ecam *,uintptr_t config,uint64_t *,uint64_t *);
unsigned pci_ecam_requester(const struct pci_ecam *,uintptr_t config);
uint32_t pci_config_read(uintptr_t,unsigned);
void pci_config_write(uintptr_t,unsigned,uint32_t);
void pci_config_write16(uintptr_t,unsigned,uint16_t);
unsigned pci_find_capability(uintptr_t,unsigned id);
bool pci_probe_bar(uintptr_t,unsigned,struct pci_bar *);
#endif
