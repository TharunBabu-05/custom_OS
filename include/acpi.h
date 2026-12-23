#ifndef OUROS_ACPI_H
#define OUROS_ACPI_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

enum { ACPI_CPU_LIMIT = 16 };
typedef const void *(*acpi_map_fn)(void *, uint64_t, size_t);
struct acpi_platform {
    uint64_t cpu[ACPI_CPU_LIMIT];
    unsigned cpu_count;
    uint64_t gicd, gicc, gic_msi, ecam, uart;
    unsigned timer_irq, timer_flags, first_bus, last_bus, gic_version;
    bool psci, hvc;
};

bool acpi_read_platform(uint64_t rsdp, acpi_map_fn map, void *context, struct acpi_platform *out);

enum { ACPI_PC_IOAPIC_LIMIT = 8, ACPI_PC_PCI_LIMIT = 16 };
struct acpi_pc_ioapic {
    uint32_t address, gsi;
    uint8_t id;
};
struct acpi_pc_pci {
    uint64_t base;
    uint16_t segment;
    uint8_t first, last;
};
struct acpi_pc_register {
    uint64_t address;
    uint8_t space, width, offset, access;
};
struct acpi_pc {
    uint32_t cpu[ACPI_CPU_LIMIT];
    struct acpi_pc_ioapic ioapic[ACPI_PC_IOAPIC_LIMIT];
    struct acpi_pc_pci pci[ACPI_PC_PCI_LIMIT];
    struct acpi_pc_register serial, pm1a, pm1b, reset, pm1_event, pm1b_event, pm_timer;
    uint64_t lapic;
    unsigned cpu_count, ioapic_count, pci_count, com1_gsi, com1_flags;
    uint16_t sci_irq;
    uint8_t reset_value, pm_timer_bits;
    bool legacy_pic, fixed_power_button, hardware_reduced, low_power_s0;
    bool i8042_known, i8042_present;
};

/* Only System I/O GAS entries in the kernel's supported access profile. */
uint16_t acpi_pc_io_port(const struct acpi_pc_register *, unsigned bytes, unsigned access);
uint32_t acpi_pc_timer_delta(uint32_t first, uint32_t last, unsigned bits);
enum { ACPI_PM_TIMER_HZ = 3579545 };

bool acpi_read_pc(uint64_t rsdp, acpi_map_fn map, void *context, struct acpi_pc *out);
#endif
