#include "uefi_loader.h"

_Static_assert(offsetof(struct efi_boot_services, handle_protocol) == 152, "UEFI HandleProtocol offset");
_Static_assert(offsetof(struct efi_boot_services, exit) == 232, "UEFI ExitBootServices offset");
_Static_assert(offsetof(struct efi_boot_services, locate) == 320, "UEFI LocateProtocol offset");
_Static_assert(offsetof(struct efi_system_table, config) == 112, "UEFI configuration tables offset");

static bool guid_equal(const unsigned char *a, const unsigned char *b)
{
    for (unsigned i = 0; i < 16; ++i) {
        if (a[i] != b[i]) { return false; }
    }
    return true;
}

void efi_diagnostic(const struct efi_system_table *table, const uint16_t *message)
{
    struct text_output {
        void *reset;
        efi_status (*write)(void *, const uint16_t *);
    };
    struct text_output *console = table->consoles[3];
    if (console && console->write) { (void)console->write(console, message); }
}

enum efi_secure_boot efi_secure_boot_state(const struct efi_system_table *table)
{
    struct runtime_services {
        uint64_t header[3];
        void *before_get_variable[6];
        efi_status (*get_variable)(const uint16_t *, const void *, uint32_t *, size_t *, void *);
    };
    static const unsigned char global_guid[] = {0x61, 0xdf, 0xe4, 0x8b, 0xca, 0x93, 0xd2, 0x11,
                                                0xaa, 0x0d, 0x00, 0xe0, 0x98, 0x03, 0x2b, 0x8c};
    const struct runtime_services *runtime = table->runtime;
    size_t size = 1;
    uint8_t value = 0;
    if (!runtime || !runtime->get_variable || runtime->get_variable(u"SecureBoot", global_guid, NULL, &size, &value) ||
        size != 1 || value > 1) {
        return EFI_SECURE_UNKNOWN;
    }
    return value ? EFI_SECURE_ENABLED : EFI_SECURE_DISABLED;
}

efi_status efi_get_map(const struct efi_boot_services *boot, void *storage, size_t capacity, struct efi_map *map)
{
    map->data = storage;
    map->bytes = capacity;
    efi_status result = boot->get_map(&map->bytes, storage, &map->key, &map->stride, &map->revision);
    if (result) { return result; }
    if (map->revision != 1 || map->stride < sizeof(struct efi_descriptor) || (map->stride & 7) || !map->bytes ||
        map->bytes > capacity || map->bytes % map->stride) {
        return EFI_UNSUPPORTED;
    }
    return 0;
}

const void *efi_map_acpi(void *context, uint64_t address, size_t bytes)
{
    const struct efi_map *map = context;
    const unsigned char *data = map->data;
    if (!address || !bytes) { return NULL; }
    for (size_t i = 0; i < map->bytes; i += map->stride) {
        const struct efi_descriptor *row = (const void *)(data + i);
        uint64_t start = row->physical;
        if (row->pages > (UINT64_MAX - start) / 4096) { continue; }
        uint64_t end = start + row->pages * 4096;
        if ((row->type == 4 || row->type == 6 || row->type == 9 || row->type == 10) && address >= start &&
            address < end && bytes <= end - address) {
            return (const void *)(uintptr_t)address;
        }
    }
    return NULL;
}

uint64_t efi_acpi_root(const struct efi_system_table *table)
{
    static const unsigned char acpi2[] = {0x71, 0xe8, 0x68, 0x88, 0xf1, 0xe4, 0xd3, 0x11,
                                          0xbc, 0x22, 0,    0x80, 0xc7, 0x3c, 0x88, 0x81};
    static const unsigned char acpi1[] = {0x30, 0x2d, 0x9d, 0xeb, 0x88, 0x2d, 0xd3, 0x11,
                                          0x9a, 0x16, 0,    0x90, 0x27, 0x3f, 0xc1, 0x4d};
    uint64_t legacy = 0;
    if (!table->config || table->config_count > 4096) { return 0; }
    for (size_t i = 0; i < table->config_count; ++i) {
        const struct efi_config_table *row = &table->config[i];
        if (guid_equal(row->guid, acpi2)) { return (uintptr_t)row->data; }
        if (guid_equal(row->guid, acpi1)) { legacy = (uintptr_t)row->data; }
    }
    return legacy;
}

size_t efi_boot_path(const struct efi_boot_services *boot, void *image, unsigned char path[EFI_DEVICE_PATH_CAPACITY])
{
    static const unsigned char loaded_image[] = {0xa1, 0x31, 0x1b, 0x5b, 0x62, 0x95, 0xd2, 0x11,
                                                 0x8e, 0x3f, 0,    0xa0, 0xc9, 0x69, 0x72, 0x3b};
    static const unsigned char device_path[] = {0x91, 0x6e, 0x57, 0x09, 0x3f, 0x6d, 0xd2, 0x11,
                                                0x8e, 0x39, 0,    0xa0, 0xc9, 0x69, 0x72, 0x3b};
    struct loaded_image {
        uint32_t revision;
        void *parent, *system, *device;
    };
    struct loaded_image *loaded = NULL;
    const unsigned char *source = NULL;
    if (boot->handle_protocol(image, loaded_image, (void **)&loaded) || !loaded || !loaded->device ||
        boot->handle_protocol(loaded->device, device_path, (void **)&source) || !source) {
        return 0;
    }
    for (size_t at = 0; at + 4 <= EFI_DEVICE_PATH_CAPACITY;) {
        size_t length = source[at + 2] | (size_t)source[at + 3] << 8;
        if (length < 4 || length > EFI_DEVICE_PATH_CAPACITY - at) { return 0; }
        if (source[at] == 0x7f && source[at + 1] == 0xff) {
            if (length != 4 || !at) { return 0; }
            size_t bytes = at + length;
            for (size_t i = 0; i < bytes; ++i) { path[i] = source[i]; }
            return bytes;
        }
        at += length;
    }
    return 0;
}
