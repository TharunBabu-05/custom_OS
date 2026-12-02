#ifndef OS_RP1_MSIX_H
#define OS_RP1_MSIX_H
#include "usb.h"

#define RP1_MIP_CPU 0x1000130000ULL
#define RP1_MIP_DOORBELL 0xfffffff000ULL
#define RP1_MIP_PAGE_BYTES 0x1000u

enum { RP1_PCIE_SPAN=0x9310, RP1_PCI_CONFIG_DATA=0x8000, RP1_PCI_CONFIG_INDEX=0x9000,
       RP1_PCI_LINK_STATUS=0x4068, RP1_PCI_CONFIG_BYTES=0x100, RP1_MSIX_BAR_BYTES=0x4000 };
struct rp1_msix {
    uint64_t table_bus,pba_bus,peripheral_bus;
    uint16_t control,entries;
    uint8_t capability,bus;
    bool msi_enabled;
};
struct rp1_pci_header { uint32_t link,buses,header; };
enum rp1_pci_result {
    RP1_PCI_OK, RP1_PCI_BRIDGE, RP1_PCI_LINK, RP1_PCI_BUS, RP1_PCI_SELECTOR, RP1_PCI_ENDPOINT,
    RP1_PCI_CAPABILITY, RP1_PCI_RESTORE, RP1_PCI_BUS_SETUP, RP1_PCI_BUS_RESTORE, RP1_PCI_UART,
    RP1_PCI_BUSY
};
typedef bool (*rp1_pci_write)(void *,uint32_t,uint32_t);
bool rp1_pci_description(const void *,size_t);
enum rp1_pci_result rp1_msix_read(const struct xhci_observer *,rp1_pci_write,
                                  struct rp1_pci_header *,struct rp1_msix *);
/* The caller owns the bridge and has verified that RP1 DMA is idle. */
enum rp1_pci_result rp1_msix_read_unnumbered(const struct xhci_observer *,rp1_pci_write,uint64_t uart,
                                           struct rp1_msix *);
bool rp1_pci_cpu_address(const struct xhci_observer *,uint64_t bus,uint32_t bytes,uint64_t *cpu);
struct rp1_msix_bar { uint64_t cpu; uint32_t entry,pending_offset,pending_mask; };
struct rp1_route;
struct rp1_mip;
struct rp1_msix_vector { unsigned line,intid; uint32_t data; uint64_t address; };
bool rp1_msix_vector_plan(const struct rp1_route *,const struct rp1_mip *,struct rp1_msix_vector *);
bool rp1_msix_bar_address(const struct xhci_observer *,const struct rp1_msix *,
                          unsigned line,uint64_t uart,struct rp1_msix_bar *);
enum rp1_msix_vector_result { RP1_VECTOR_OK,RP1_VECTOR_BUSY,RP1_VECTOR_IO,RP1_VECTOR_RESTORE };
/* Caller owns BAR0 and has verified that both PCI MSI modes are disabled. */
enum rp1_msix_vector_result rp1_msix_vector_test(const struct xhci_observer *,rp1_pci_write,
                                                 const struct rp1_msix_bar *,const struct rp1_msix_vector *);
enum rp1_mip_aperture { RP1_MIP_UNAVAILABLE, RP1_MIP_UNMAPPED, RP1_MIP_MAPPED, RP1_MIP_CONFLICT };
struct rp1_mip_window { unsigned mapped_bar,vacant_bar; };
enum rp1_mip_aperture rp1_mip_aperture_read(const struct xhci_observer *,struct rp1_mip_window *);
enum rp1_mip_test_result { RP1_MIP_TEST_OK, RP1_MIP_TEST_REFUSED, RP1_MIP_TEST_SETUP, RP1_MIP_TEST_RESTORE };
/* Briefly map and restore a vacant extended inbound BAR. Caller owns the bridge. */
enum rp1_mip_test_result rp1_mip_aperture_test(const struct xhci_observer *,rp1_pci_write,
                                               const struct rp1_msix *,unsigned *bar);
#endif
