#include "virtio_rng.h"
#include "virtio_mmio.h"
#include "crypto.h"
#include "cpu.h"
#include "mmu.h"

static struct virtio_mmio rng;
static uint16_t rng_index;
static bool rng_online, rng_busy, rng_scanned;
static unsigned char previous[32];
static bool have_previous;
bool virtio_rng_ready(void)
{
    if (!rng_scanned && mmu_enabled()) {
        rng_scanned = true;
        rng_online = virtio_mmio_attach(&rng, 4, 1, 0, 0, "virtio-rng");
        rng_index = 0;
    }
    return rng_online;
}
static enum block_result read_block(unsigned char block[32])
{
    size_t at = 0;
    while (at < 32) {
        virtio_mmio_submit(&rng, 0, 0, (unsigned)(32 - at), true);
        virtio_mmio_write(rng.base, VMMIO_NOTIFY, 0);
        uint64_t start = timer_ticks(), limit = timer_frequency() / 2;
        int id;
        unsigned length;
        do {
            id = virtio_queue_pop(rng.queues, &rng_index, &length);
        } while (id == -1 && timer_ticks() - start < limit);
        if (id != 0 || !length || length > 32 - at) { return id == -1 ? BLOCK_TIMEOUT : BLOCK_IO; }
        for (unsigned i = 0; i < length; ++i) { block[at + i] = rng.queues->buffers[0][i]; }
        crypto_wipe(rng.queues->buffers[0], length);
        at += length;
        virtio_mmio_ack(rng.base);
    }
    if (have_previous && crypto_equal(previous, block, 32)) { return BLOCK_IO; }
    for (unsigned i = 0; i < 32; ++i) { previous[i] = block[i]; }
    have_previous = true;
    return BLOCK_OK;
}

enum block_result virtio_rng_read(void *out, size_t bytes)
{
    if (!out || !bytes || bytes > 256) { return BLOCK_ARGUMENT; }
    crypto_wipe(out, bytes);
    if (rng_busy || !virtio_rng_ready()) { return BLOCK_NOT_READY; }
    rng_busy = true;
    enum block_result result = BLOCK_OK;
    unsigned char block[32];
    for (size_t at = 0; at < bytes;) {
        result = read_block(block);
        if (result != BLOCK_OK) { break; }
        size_t count = bytes - at < sizeof(block) ? bytes - at : sizeof(block);
        for (size_t i = 0; i < count; ++i) { ((unsigned char *)out)[at + i] = block[i]; }
        at += count;
    }
    crypto_wipe(block, sizeof(block));
    if (result != BLOCK_OK) {
        crypto_wipe(out, bytes);
        crypto_wipe(previous, sizeof(previous));
        have_previous = false;
        rng_online = false;
    }
    rng_busy = false;
    return result;
}
