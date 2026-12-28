#ifndef OUROS_VIRTIO_MMIO_H
#define OUROS_VIRTIO_MMIO_H
#include <stdbool.h>
#include <stdint.h>

enum {
    VIRTIO_QUEUE_SIZE = 8,
    VIRTIO_BUFFER_SIZE = 1536,
    VMMIO_MAGIC = 0,
    VMMIO_VERSION = 4,
    VMMIO_DEVICE = 8,
    VMMIO_FEATURES = 0x10,
    VMMIO_FEATURE_SEL = 0x14,
    VMMIO_DRIVER_FEATURES = 0x20,
    VMMIO_DRIVER_FEATURE_SEL = 0x24,
    VMMIO_QUEUE_SEL = 0x30,
    VMMIO_QUEUE_MAX = 0x34,
    VMMIO_QUEUE_NUM = 0x38,
    VMMIO_QUEUE_READY = 0x44,
    VMMIO_NOTIFY = 0x50,
    VMMIO_IRQ_STATUS = 0x60,
    VMMIO_IRQ_ACK = 0x64,
    VMMIO_STATUS = 0x70,
    VMMIO_DESC_ADDR = 0x80,
    VMMIO_AVAIL_ADDR = 0x90,
    VMMIO_USED_ADDR = 0xa0,
    VMMIO_CONFIG_GENERATION = 0xfc,
    VMMIO_CONFIG = 0x100
};
struct virtio_descriptor {
    uint64_t address;
    uint32_t length;
    uint16_t flags, next;
};
struct virtio_queue {
    struct virtio_descriptor descriptors[VIRTIO_QUEUE_SIZE] __attribute__((aligned(16)));
    struct {
        uint16_t flags, index, ring[VIRTIO_QUEUE_SIZE], event;
    } available;
    volatile struct {
        uint16_t flags, index;
        struct {
            uint32_t id, length;
        } ring[VIRTIO_QUEUE_SIZE];
    } used;
    unsigned char buffers[VIRTIO_QUEUE_SIZE][VIRTIO_BUFFER_SIZE] __attribute__((aligned(16)));
};
struct virtio_mmio {
    uintptr_t base;
    struct virtio_queue *queues;
    unsigned pages, ticket;
    uint32_t features;
};
void virtio_barrier(void);
void virtio_mmio_inventory(void (*emit)(const char *));
uint32_t virtio_mmio_read(uintptr_t base, unsigned offset);
void virtio_mmio_write(uintptr_t base, unsigned offset, uint32_t);
bool virtio_mmio_attach(
    struct virtio_mmio *, unsigned device, unsigned queues, uint32_t required, uint32_t optional, const char *owner);
bool virtio_mmio_attach_after(
    struct virtio_mmio *, unsigned device, unsigned queues, uint32_t required, uint32_t optional, const char *owner,
    uintptr_t previous);
bool virtio_mmio_release(struct virtio_mmio *);
/* Let the device interrupt when it adds used buffers to this queue. */
void virtio_mmio_interrupts(struct virtio_mmio *, unsigned queue, bool enabled);
/* GIC interrupt ID of an attached transport on QEMU virt; 0 if unknown. */
unsigned virtio_mmio_intid(const struct virtio_mmio *);
void virtio_mmio_ack(uintptr_t base);
void virtio_mmio_submit(struct virtio_mmio *, unsigned port, unsigned id, unsigned length, bool device_writes);
/* One descriptor chain over descriptors first..first+count-1, each part at
 * any DMA address (task 601: virtio-snd needs readable then writable parts). */
struct virtio_part {
    uint64_t address;
    uint32_t length;
    bool device_writes;
};
void virtio_mmio_submit_chain(
    struct virtio_mmio *, unsigned port, unsigned first, const struct virtio_part *parts, unsigned count);
int virtio_queue_pop(struct virtio_queue *, uint16_t *index, unsigned *length);
#endif
