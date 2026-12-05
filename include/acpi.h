#ifndef OUROS_ACPI_H
#define OUROS_ACPI_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

enum { ACPI_CPU_LIMIT = 16 };
typedef const void *(*acpi_map_fn)(void *,uint64_t,size_t);
struct acpi_platform {
    uint64_t cpu[ACPI_CPU_LIMIT];
    unsigned cpu_count;
    uint64_t gicd,gicc,gic_msi,ecam,uart;
    unsigned timer_irq,timer_flags,first_bus,last_bus,gic_version;
    bool psci,hvc;
};

bool acpi_read_platform(uint64_t rsdp,acpi_map_fn map,void *context,struct acpi_platform *out);
#endif
