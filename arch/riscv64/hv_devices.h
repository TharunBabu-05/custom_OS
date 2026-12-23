#ifndef OUROS_RV_HV_DEVICES_H
#define OUROS_RV_HV_DEVICES_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

enum { RV_VIRTIO_QUEUE = 16, RV_VIRTUAL_DISK_BYTES = 65536 };
struct rv_virtqueue {
    uint64_t desc, avail, used;
    uint16_t count, cursor, completed, ready;
};
struct rv_virtio_device {
    struct rv_virtqueue queue[2];
    uint32_t feature_select, driver_select, features[2], selector, status, interrupt;
};
struct rv_hv_devices {
    struct rv_virtio_device block, console;
    uint32_t disk_bytes;
    unsigned char disk[RV_VIRTUAL_DISK_BYTES];
};
struct rv_hv_device_io {
    void *context;
    bool (*range)(void *, uint64_t, size_t, bool);
    bool (*copy)(void *, uint64_t, void *, size_t, bool);
    int (*receive)(void *);
    void (*send)(void *, uint8_t);
    unsigned (*available)(void *);
};
bool rv_devices_valid(const struct rv_hv_devices *, const struct rv_hv_device_io *);
bool rv_devices_mmio(struct rv_hv_devices *, const struct rv_hv_device_io *, uint64_t, bool, uint32_t *);
void rv_devices_poll(struct rv_hv_devices *, const struct rv_hv_device_io *);
#endif
