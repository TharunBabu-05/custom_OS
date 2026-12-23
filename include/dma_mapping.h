#ifndef OUROS_DMA_MAPPING_H
#define OUROS_DMA_MAPPING_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

struct dma_window {
    uint64_t cpu, bus, bytes;
};
struct dma_buffer {
    void *cpu;
    uint64_t physical;
    size_t bytes;
};
enum dma_direction { DMA_TO_DEVICE, DMA_FROM_DEVICE, DMA_BIDIRECTIONAL };
enum { DMA_MAX_SEGMENTS = 16 };
struct dma_policy {
    struct dma_window window;
    uint64_t address_mask;
    size_t alignment, cache_line;
    void *context;
    /* A cache callback is needed for direct, cached, noncoherent transfers. */
    void (*cache_sync)(void *, void *, size_t, enum dma_direction, bool for_cpu);
    void (*barrier)(void *);
    bool coherent;
};
struct dma_segment {
    struct dma_buffer source;
    void *bounce;
    uint64_t bus;
};
struct dma_mapping {
    struct dma_policy policy;
    struct dma_segment segment[DMA_MAX_SEGMENTS];
    enum dma_direction direction;
    size_t count;
};

static inline bool dma_bus_address(
    const struct dma_window *w, uint64_t physical, size_t bytes, uint64_t mask, size_t alignment, uint64_t *bus)
{
    if (!w || !bus || !alignment || (alignment & (alignment - 1)) || !bytes || physical < w->cpu ||
        bytes - 1 > UINT64_MAX - physical) {
        return false;
    }
    uint64_t offset = physical - w->cpu;
    if (offset >= w->bytes || bytes > w->bytes - offset || offset > UINT64_MAX - w->bus) { return false; }
    uint64_t address = w->bus + offset;
    if ((address & (alignment - 1)) || address > mask || bytes - 1 > mask - address) { return false; }
    *bus = address;
    return true;
}
/* The owner pins the source buffers and holds exclusive ownership until unmap.
 * Bounce storage is exclusively owned, uncached or coherent, and optional. */
bool dma_map_sg(
    struct dma_mapping *, const struct dma_policy *, const struct dma_buffer *, size_t, const struct dma_buffer *bounce,
    enum dma_direction);
/* Stop the device first. completed is the successfully transferred SG prefix in bytes. */
bool dma_unmap_sg(struct dma_mapping *, bool quiesced, size_t completed);
#endif
