/* VirtIO sound driver (task 601): controlq requests, and TX and RX periods
 * of two DMA pages each, about 43 ms: output [xfer header][PCM][status],
 * input [xfer header][status pad][PCM][status]. Two descriptors per period,
 * four periods in flight per direction: 170 ms, enough to ride out a host
 * stall that drained an 85 ms ring in a 10-minute run. */
#include "virtio_snd.h"
#include "cpu.h"
#include "memory.h"
#include "mmu.h"
#include "virtio_mmio.h"
#include <string.h>

enum {
    DEVICE_ID = 25,
    CONTROLQ = 0,
    EVENTQ = 1,
    TXQ = 2,
    RXQ = 3,
    SLOT = 2 * PAGE_SIZE,
    R_PCM_INFO = 0x0100,
    R_PCM_SET_PARAMS = 0x0101,
    R_PCM_PREPARE = 0x0102,
    R_PCM_RELEASE = 0x0103,
    R_PCM_START = 0x0104,
    R_PCM_STOP = 0x0105,
    S_OK = 0x8000,
    DIRECTION_OUTPUT = 0,
    DIRECTION_INPUT = 1,
    FORMAT_S16 = 5,
    RATE_48000 = 7,
    INFO_BYTES = 32,
    STREAMS_MAX = 4
};
_Static_assert(8 + VIRTIO_SND_PERIOD_BYTES + 8 <= SLOT, "a period fits its page");
_Static_assert(2 * VIRTIO_SND_PERIODS <= VIRTIO_QUEUE_SIZE, "two descriptors per period");

static struct virtio_mmio snd;
static struct {
    bool attached, scanned, prepared_out, prepared_in;
    uint16_t used[4];
    unsigned in_flight, rx_in_flight;
    struct virtio_snd_stats stats;
    uint64_t pages; /* TX periods, then RX periods */
} state;

static void put32(unsigned char *p, uint32_t v)
{
    for (unsigned i = 0; i < 4; ++i) { p[i] = (unsigned char)(v >> (8 * i)); }
}
static uint32_t get32(const unsigned char *p)
{ return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }
static uint64_t get64(const unsigned char *p) { return (uint64_t)get32(p) | (uint64_t)get32(p + 4) << 32; }
static unsigned char *area(unsigned queue)
{ return (unsigned char *)(uintptr_t)(state.pages + (queue == RXQ ? VIRTIO_SND_PERIODS * SLOT : 0)); }
static void notify(unsigned queue)
{
    virtio_barrier();
    virtio_mmio_write(snd.base, VMMIO_NOTIFY, queue);
}

/* One control request in buffers[0] and its response in buffers[1]. */
static bool control(const unsigned char *request, unsigned bytes, unsigned char *response, unsigned capacity)
{
    struct virtio_queue *q = &snd.queues[CONTROLQ];
    if (bytes > VIRTIO_BUFFER_SIZE || capacity < 4 || capacity > VIRTIO_BUFFER_SIZE) { return false; }
    memcpy(q->buffers[0], request, bytes);
    memset(q->buffers[1], 0, capacity);
    const struct virtio_part parts[] = {
        {(uintptr_t)q->buffers[0], bytes, false}, {(uintptr_t)q->buffers[1], capacity, true}};
    virtio_mmio_submit_chain(&snd, CONTROLQ, 0, parts, 2);
    notify(CONTROLQ);
    uint64_t start = timer_ticks(), limit = timer_frequency();
    unsigned length;
    int id;
    do {
        id = virtio_queue_pop(q, &state.used[CONTROLQ], &length);
    } while (id == -1 && timer_ticks() - start < limit);
    virtio_mmio_ack(snd.base);
    if (id != 0 || length < 4 || get32(q->buffers[1]) != S_OK) {
        ++state.stats.errors;
        return false;
    }
    memcpy(response, q->buffers[1], length < capacity ? length : capacity);
    return true;
}
static bool stream_request(uint32_t code, uint32_t stream)
{
    unsigned char request[8], response[4];
    put32(request, code);
    put32(request + 4, stream);
    return control(request, sizeof(request), response, sizeof(response));
}

bool virtio_snd_present(void)
{
    if (!state.scanned) {
        state.scanned = true;
        state.attached = virtio_mmio_attach(&snd, DEVICE_ID, 4, 0, 0, "virtio-snd") &&
            page_pool_alloc(PAGE_POOL_DMA, 2 * VIRTIO_SND_PERIODS * SLOT / PAGE_SIZE,
                            (struct memory_range){0, PMM_ADDRESS_LIMIT}, &state.pages) &&
            mmu_dma_buffer(state.pages, 2 * VIRTIO_SND_PERIODS * SLOT);
    }
    return state.attached;
}

/* The first stream in direction with 2-channel S16 at 48 kHz. */
static bool find_streams(void)
{
    uint32_t streams = virtio_mmio_read(snd.base, VMMIO_CONFIG + 4);
    state.stats.streams = streams;
    state.stats.output = state.stats.input = UINT32_MAX;
    if (!streams) { return false; }
    unsigned count = streams < STREAMS_MAX ? streams : STREAMS_MAX;
    unsigned char request[16], response[4 + STREAMS_MAX * INFO_BYTES];
    put32(request, R_PCM_INFO);
    put32(request + 4, 0);
    put32(request + 8, count);
    put32(request + 12, INFO_BYTES);
    if (!control(request, sizeof(request), response, 4 + count * INFO_BYTES)) { return false; }
    for (unsigned i = 0; i < count; ++i) {
        const unsigned char *info = response + 4 + i * INFO_BYTES;
        uint64_t formats = get64(info + 8), rates = get64(info + 16);
        unsigned direction = info[24], minimum = info[25], maximum = info[26];
        if (!(formats >> FORMAT_S16 & 1) || !(rates >> RATE_48000 & 1) || minimum > 2 || maximum < 2) { continue; }
        uint32_t *slot = direction == DIRECTION_OUTPUT ? &state.stats.output
            : direction == DIRECTION_INPUT             ? &state.stats.input
                                                       : NULL;
        if (slot && *slot == UINT32_MAX) { *slot = i; }
    }
    return state.stats.output != UINT32_MAX;
}
static bool set_params(uint32_t stream)
{
    unsigned char request[24] = {0}, response[4];
    put32(request, R_PCM_SET_PARAMS);
    put32(request + 4, stream);
    put32(request + 8, VIRTIO_SND_PERIODS * VIRTIO_SND_PERIOD_BYTES);
    put32(request + 12, VIRTIO_SND_PERIOD_BYTES);
    put32(request + 16, 0);
    request[20] = 2;
    request[21] = FORMAT_S16;
    request[22] = RATE_48000;
    return control(request, sizeof(request), response, sizeof(response));
}

static void submit_tx(unsigned period, virtio_snd_fill fill, void *context)
{
    unsigned char *slot = area(TXQ) + period * SLOT, *pcm = slot + 4;
    put32(slot, state.stats.output);
    unsigned bytes = fill ? fill(context, pcm, VIRTIO_SND_PERIOD_BYTES) : 0;
    if (bytes < VIRTIO_SND_PERIOD_BYTES) {
        memset(pcm + bytes, 0, VIRTIO_SND_PERIOD_BYTES - bytes);
        state.stats.underruns += state.stats.periods > VIRTIO_SND_PERIODS;
    }
    const struct virtio_part parts[] = {
        {(uintptr_t)slot, 4 + VIRTIO_SND_PERIOD_BYTES, false}, {(uintptr_t)(slot + SLOT - 8), 8, true}};
    virtio_mmio_submit_chain(&snd, TXQ, 2 * period, parts, 2);
    ++state.in_flight;
}
static void submit_rx(unsigned period)
{
    unsigned char *slot = area(RXQ) + period * SLOT;
    put32(slot, state.stats.input);
    const struct virtio_part parts[] = {
        {(uintptr_t)slot, 4, false}, {(uintptr_t)(slot + 8), VIRTIO_SND_PERIOD_BYTES + 8, true}};
    virtio_mmio_submit_chain(&snd, RXQ, 2 * period, parts, 2);
    ++state.rx_in_flight;
}

bool virtio_snd_start(virtio_snd_fill fill, void *context)
{
    if (state.stats.streaming) { return true; }
    if (!virtio_snd_present() || !find_streams() || !set_params(state.stats.output) ||
        !stream_request(R_PCM_PREPARE, state.stats.output)) {
        return false;
    }
    state.prepared_out = true;
    state.stats.periods = state.stats.underruns = 0;
    for (unsigned i = 0; i < VIRTIO_SND_PERIODS; ++i) { submit_tx(i, fill, context); }
    notify(TXQ);
    if (!stream_request(R_PCM_START, state.stats.output)) {
        (void)virtio_snd_stop();
        return false;
    }
    state.stats.streaming = true;
    return true;
}

/* Wait for the device to return queued buffers after STOP. */
static void drain(unsigned queue, unsigned *in_flight)
{
    uint64_t start = timer_ticks(), limit = timer_frequency() / 2;
    unsigned length;
    while (*in_flight && timer_ticks() - start < limit) {
        if (virtio_queue_pop(&snd.queues[queue], &state.used[queue], &length) >= 0) { --*in_flight; }
    }
    virtio_mmio_ack(snd.base);
}

bool virtio_snd_stop(void)
{
    bool ok = virtio_snd_capture_stop();
    if (state.stats.streaming) { ok = stream_request(R_PCM_STOP, state.stats.output) && ok; }
    state.stats.streaming = false;
    /* QEMU returns the queued buffers on RELEASE, not on STOP. */
    if (state.prepared_out) { ok = stream_request(R_PCM_RELEASE, state.stats.output) && ok; }
    state.prepared_out = false;
    drain(TXQ, &state.in_flight);
    return ok && !state.in_flight;
}

bool virtio_snd_capture_start(void)
{
    if (state.stats.capturing) { return true; }
    if (!virtio_snd_present() || (state.stats.input == UINT32_MAX && !find_streams()) ||
        state.stats.input == UINT32_MAX || !set_params(state.stats.input) ||
        !stream_request(R_PCM_PREPARE, state.stats.input)) {
        return false;
    }
    state.prepared_in = true;
    state.stats.rx_periods = 0;
    for (unsigned i = 0; i < VIRTIO_SND_PERIODS; ++i) { submit_rx(i); }
    notify(RXQ);
    if (!stream_request(R_PCM_START, state.stats.input)) {
        (void)virtio_snd_capture_stop();
        return false;
    }
    state.stats.capturing = true;
    return true;
}

bool virtio_snd_capture_stop(void)
{
    bool ok = true;
    if (state.stats.capturing) { ok = stream_request(R_PCM_STOP, state.stats.input); }
    state.stats.capturing = false;
    if (state.prepared_in) { ok = stream_request(R_PCM_RELEASE, state.stats.input) && ok; }
    state.prepared_in = false;
    drain(RXQ, &state.rx_in_flight);
    return ok && !state.rx_in_flight;
}

void virtio_snd_service(virtio_snd_fill fill, void *context, virtio_snd_capture capture, void *capture_context)
{
    if (!state.attached) { return; }
    unsigned length;
    int id;
    bool refill = false, requeue = false;
    while (state.stats.streaming && (id = virtio_queue_pop(&snd.queues[TXQ], &state.used[TXQ], &length)) >= 0) {
        --state.in_flight;
        if (id & 1 || (unsigned)id / 2 >= VIRTIO_SND_PERIODS ||
            get32(area(TXQ) + (unsigned)id / 2 * SLOT + SLOT - 8) != S_OK) {
            ++state.stats.errors;
        }
        ++state.stats.periods;
        if (!(id & 1) && (unsigned)id / 2 < VIRTIO_SND_PERIODS) {
            submit_tx((unsigned)id / 2, fill, context);
            refill = true;
        }
    }
    while (state.stats.capturing && (id = virtio_queue_pop(&snd.queues[RXQ], &state.used[RXQ], &length)) >= 0) {
        --state.rx_in_flight;
        unsigned period = (unsigned)id / 2;
        if (id & 1 || period >= VIRTIO_SND_PERIODS || length < 8) {
            ++state.stats.errors;
            continue;
        }
        /* The status ends the writable part; the used length counts it. */
        unsigned char *slot = area(RXQ) + period * SLOT + 8;
        unsigned bytes = length - 8 > VIRTIO_SND_PERIOD_BYTES ? VIRTIO_SND_PERIOD_BYTES : length - 8;
        if (get32(slot + VIRTIO_SND_PERIOD_BYTES) != S_OK) {
            ++state.stats.errors;
        } else if (capture) {
            capture(capture_context, slot, bytes & ~3u);
        }
        ++state.stats.rx_periods;
        submit_rx(period);
        requeue = true;
    }
    if (refill) { notify(TXQ); }
    if (requeue) { notify(RXQ); }
    if (refill || requeue) { virtio_mmio_ack(snd.base); }
}

void virtio_snd_stats(struct virtio_snd_stats *out)
{
    if (out) { *out = state.stats; }
}
