#ifndef OS_NVME_H
#define OS_NVME_H
#include "block.h"
#include <stdbool.h>
#include <stdint.h>

enum { NVME_QUEUE_DEPTH = 16, NVME_DMA_PAGES = 5, NVME_BAR_APERTURE = 0x4000 };

struct nvme_queue {
    uint32_t *submission;
    volatile uint32_t *completion;
    unsigned tail, head, phase;
};

struct nvme_io_ops {
    void *context;
    uint32_t (*read32)(void *context, unsigned offset);
    void (*write32)(void *context, unsigned offset, uint32_t value);
    uint64_t (*ticks)(void *context);
    uint64_t hz;
    uint64_t dma_base;
    void *phys_base;
    bool msix_irq;
    /* Optional interrupt wait for QEMU I/O completions. The adapter checks
     * the CQ phase again with interrupts masked before sleeping. */
    void (*wait_completion)(volatile uint32_t *, unsigned phase, uint64_t deadline);
};

struct nvme_controller {
    struct nvme_io_ops ops;
    struct nvme_queue queues[2];
    uint64_t sectors;
    uint32_t namespace_id;
    char serial[21];
    unsigned char nguid[16], eui64[8], serial_raw[20];
    unsigned step, commands, timeout_ms, sectors_per_lba;
    bool ready, fail_next_read, deallocate;
};

bool nvme_core_init(struct nvme_controller *, const struct nvme_io_ops *);
bool nvme_core_init_namespace(struct nvme_controller *, const struct nvme_io_ops *, uint32_t namespace_id);
bool nvme_core_shutdown(struct nvme_controller *);
bool nvme_core_recover(struct nvme_controller *);
enum block_result nvme_core_submit(
    struct nvme_controller *, unsigned queue_id, unsigned opcode, uint32_t ns, uint64_t prp, uint32_t a, uint32_t b,
    uint32_t c);
enum block_result nvme_core_io(struct nvme_controller *, uint64_t sector, void *data, bool write);
enum block_result nvme_core_flush(struct nvme_controller *);
void nvme_core_block_device(struct nvme_controller *, const char *name, bool writable, struct block_device *);
#endif
