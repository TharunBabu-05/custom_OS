#include "virtio_rng.h"
#include "virtio_mmio.h"
#include "crypto.h"
#include "cpu.h"
#include "mmu.h"

static struct virtio_mmio rng;
static uint16_t rng_index;
static bool rng_online,rng_busy,rng_scanned;
bool virtio_rng_ready(void)
{
    if (!rng_scanned && mmu_enabled()) {
        rng_scanned=true;rng_online=virtio_mmio_attach(&rng,4,1,0,0,"virtio-rng");rng_index=0;
    }
    return rng_online;
}
enum block_result virtio_rng_read(void *out,size_t bytes)
{
    if (!out || !bytes || bytes>256) { return BLOCK_ARGUMENT; }
    crypto_wipe(out,bytes);
    if (rng_busy || !virtio_rng_ready()) { return BLOCK_NOT_READY; }
    rng_busy=true;
    size_t at=0;
    while (at<bytes) {
        virtio_mmio_submit(&rng,0,0,(unsigned)(bytes-at),true);
        virtio_mmio_write(rng.base,VMMIO_NOTIFY,0);
        uint64_t start=timer_ticks(),limit=timer_frequency()/2;
        int id;unsigned length;
        do { id=virtio_queue_pop(rng.queues,&rng_index,&length); } while (id==-1 && timer_ticks()-start<limit);
        if (id!=0 || !length || length>bytes-at) {
            crypto_wipe(out,bytes);
            rng_online=false;rng_busy=false;return id==-1 ? BLOCK_TIMEOUT : BLOCK_IO;
        }
        for (unsigned i=0;i<length;++i) { ((unsigned char *)out)[at+i]=rng.queues->buffers[0][i]; }
        crypto_wipe(rng.queues->buffers[0],length);
        at+=length;virtio_mmio_ack(rng.base);
    }
    rng_busy=false;return BLOCK_OK;
}
