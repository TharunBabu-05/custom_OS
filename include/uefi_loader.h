#ifndef OUROS_UEFI_LOADER_H
#define OUROS_UEFI_LOADER_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Compile EFI callers with the native EFI ABI for the target. */
typedef uint64_t efi_status;
#define EFI_LOAD_ERROR UINT64_C(0x8000000000000001)
#define EFI_INVALID_PARAMETER UINT64_C(0x8000000000000002)
#define EFI_UNSUPPORTED UINT64_C(0x8000000000000003)
enum { EFI_DEVICE_PATH_CAPACITY = 512 };
enum efi_secure_boot { EFI_SECURE_UNKNOWN, EFI_SECURE_DISABLED, EFI_SECURE_ENABLED };

struct efi_descriptor {
    uint32_t type, pad;
    uint64_t physical, virtual_address, pages, attributes;
};

struct efi_map {
    const void *data;
    size_t bytes, stride, key;
    uint32_t revision;
};

struct efi_boot_services {
    uint64_t header[3];
    void *raise_tpl, *restore_tpl;
    efi_status (*allocate)(unsigned, unsigned, size_t, uint64_t *);
    efi_status (*release)(uint64_t, size_t);
    efi_status (*get_map)(size_t *, void *, size_t *, size_t *, uint32_t *);
    void *before_handle[11];
    efi_status (*handle_protocol)(void *, const void *, void **);
    void *before_exit[9];
    efi_status (*exit)(void *, size_t);
    void *before_locate[10];
    efi_status (*locate)(const void *, void *, void **);
};

struct efi_config_table {
    unsigned char guid[16];
    const void *data;
};
struct efi_system_table {
    uint64_t header[3], vendor;
    uint32_t revision, pad;
    void *consoles[6], *runtime;
    const struct efi_boot_services *boot;
    size_t config_count;
    const struct efi_config_table *config;
};

void efi_diagnostic(const struct efi_system_table *table, const uint16_t *message);
enum efi_secure_boot efi_secure_boot_state(const struct efi_system_table *table);
efi_status efi_get_map(const struct efi_boot_services *boot, void *storage, size_t capacity, struct efi_map *map);
const void *efi_map_acpi(void *context, uint64_t address, size_t bytes);
uint64_t efi_acpi_root(const struct efi_system_table *table);
size_t efi_boot_path(const struct efi_boot_services *boot, void *image, unsigned char path[EFI_DEVICE_PATH_CAPACITY]);
#endif
