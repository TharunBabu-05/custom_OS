/* Polled Intel HD Audio full-duplex playback and capture on QEMU virt, with cycling BDLs. */
#include "qemu_pci.h"
#include "qemu_peripherals.h"
#include "console.h"
#include "cpu.h"
#include "media.h"
#include "memory.h"
#include "mmu.h"
#include "pcm_mix.h"
#include "resources.h"
#include "virtio_snd.h"
#include <string.h>

enum {
    BAR = 0x10020000,
    APERTURE = 0x4000,
    PERIODS = 4,
    PERIOD_FRAMES = 1024,
    PERIOD_BYTES = PERIOD_FRAMES * 4,
    DMA_PAGES = PERIODS * 2 + 1,
    RX_BDL_OFFSET = 2048,
    FORMAT = 0x11,
    PCM_FIFO_BYTES = 32768
};

struct bdl {
    uint64_t address;
    uint32_t bytes, flags;
};

static struct {
    struct qemu_pci pci;
    uint64_t dma;
    unsigned ticket, stream, rx_stream;
    const char *stage;
    bool streaming, capturing, codec_adc;
    unsigned next, head, used;
    unsigned rx_next, rx_head, rx_used;
    uint64_t periods, underruns, rx_periods, rx_overruns;
    unsigned char fifo[PCM_FIFO_BYTES];
    unsigned char cap_fifo[PCM_FIFO_BYTES];
} hda;
static bool null_output, virtio_output;
static uint64_t null_due;

/* The VirtIO sound backend (task 601) drains and fills the same FIFOs. */
static unsigned virtio_fill(void *context, unsigned char *out, unsigned bytes)
{
    (void)context;
    unsigned count = hda.used < bytes ? hda.used & ~3u : bytes;
    for (unsigned i = 0; i < count; ++i) { out[i] = hda.fifo[(hda.head + i) % PCM_FIFO_BYTES]; }
    hda.head = (hda.head + count) % PCM_FIFO_BYTES;
    hda.used -= count;
    return count;
}
static void virtio_capture(void *context, const unsigned char *data, unsigned bytes)
{
    (void)context;
    if (hda.rx_used + bytes > PCM_FIFO_BYTES) {
        unsigned drop = hda.rx_used + bytes - PCM_FIFO_BYTES;
        hda.rx_head = (hda.rx_head + drop) % PCM_FIFO_BYTES;
        hda.rx_used -= drop;
        ++hda.rx_overruns;
    }
    unsigned tail = (hda.rx_head + hda.rx_used) % PCM_FIFO_BYTES;
    for (unsigned i = 0; i < bytes; ++i) { hda.cap_fifo[(tail + i) % PCM_FIFO_BYTES] = data[i]; }
    hda.rx_used += bytes;
    ++hda.rx_periods;
}

static uint32_t r32(unsigned offset) { return *(volatile uint32_t *)(uintptr_t)(BAR + offset); }
static uint16_t r16(unsigned offset) { return *(volatile uint16_t *)(uintptr_t)(BAR + offset); }
static uint8_t r8(unsigned offset) { return *(volatile uint8_t *)(uintptr_t)(BAR + offset); }
static void w32(unsigned offset, uint32_t value) { *(volatile uint32_t *)(uintptr_t)(BAR + offset) = value; }
static void w16(unsigned offset, uint16_t value) { *(volatile uint16_t *)(uintptr_t)(BAR + offset) = value; }
static void w8(unsigned offset, uint8_t value) { *(volatile uint8_t *)(uintptr_t)(BAR + offset) = value; }
static void fence(void) { __asm__ volatile("dsb sy" ::: "memory"); }

static bool wait_mask(unsigned reg, unsigned mask, unsigned want)
{
    uint64_t first = timer_ticks(), limit = timer_frequency() / 4;
    do {
        if ((r32(reg) & mask) == want) { return true; }
    } while (timer_ticks() - first < limit);
    return false;
}

static bool verb(unsigned codec, unsigned node, unsigned command, uint32_t *response)
{
    if (!wait_mask(0x68, 1, 0)) { return false; }
    w16(0x68, 2);
    w32(0x60, (codec << 28) | (node << 20) | command);
    w16(0x68, 1);
    if (!wait_mask(0x68, 3, 2)) { return false; }
    *response = r32(0x64);
    w16(0x68, 2);
    return true;
}

static bool find_connection(unsigned codec, unsigned dst, unsigned target, unsigned *index_out)
{
    uint32_t reply;
    if (!verb(codec, dst, 0xf000e, &reply) || (reply & 128) || !(reply & 127)) { return false; }
    unsigned connections = reply & 127;
    for (unsigned index = 0; index < connections; index += 4) {
        if (!verb(codec, dst, 0xf0200 | index, &reply)) { return false; }
        for (unsigned i = 0; i < 4 && index + i < connections; ++i) {
            if (((reply >> (8 * i)) & 255) == target) {
                *index_out = index + i;
                return true;
            }
        }
    }
    return false;
}

static void configure_adc(unsigned codec, unsigned group, unsigned adc, unsigned adc_wcap, unsigned pin_in)
{
    hda.codec_adc = false;
    if (!adc || !pin_in) { return; }
    uint32_t reply;
    unsigned in_index = 0;
    if (!find_connection(codec, adc, pin_in, &in_index)) { in_index = 0; }
    if ((adc_wcap & 2) && verb(codec, (adc_wcap & 8) ? adc : group, 0xf000d, &reply)) {
        (void)verb(codec, adc, 0x37000 | (reply & 127), &reply);
    }
    if ((adc_wcap & 4) && verb(codec, (adc_wcap & 8) ? adc : group, 0xf0012, &reply)) {
        (void)verb(codec, adc, 0x3b000 | (reply & 127), &reply);
    }
    if (!verb(codec, pin_in, 0x70500, &reply) || !verb(codec, adc, 0x70500, &reply) ||
        !verb(codec, pin_in, 0x70720, &reply) || !verb(codec, adc, 0x70100 | in_index, &reply) ||
        !verb(codec, adc, 0x70620, &reply) || !verb(codec, adc, 0x20000 | FORMAT, &reply)) {
        return;
    }
    hda.codec_adc = true;
}

static bool configure_codec(unsigned codec)
{
    hda.stage = "codec root";
    uint32_t reply;
    if (!verb(codec, 0, 0xf0004, &reply)) { return false; }
    unsigned node = (reply >> 16) & 255, count = reply & 255;
    unsigned group = 0;
    for (unsigned i = 0; i < count && node + i < 128; ++i) {
        if (verb(codec, node + i, 0xf0005, &reply) && (reply & 255) == 1) {
            group = node + i;
            break;
        }
    }
    if (!group || !verb(codec, group, 0xf0004, &reply)) { return false; }
    hda.stage = "codec widgets";
    node = (reply >> 16) & 255;
    count = reply & 255;
    unsigned dac = 0, pin_out = 0, dac_wcap = 0;
    unsigned adc = 0, pin_in = 0, adc_wcap = 0;
    for (unsigned i = 0; i < count && node + i < 128; ++i) {
        if (!verb(codec, node + i, 0xf0009, &reply)) { return false; }
        unsigned type = (reply >> 20) & 15;
        if (type == 0 && (reply & 1) && !dac) {
            dac = node + i;
            dac_wcap = reply;
        }
        if (type == 1 && !adc) {
            adc = node + i;
            adc_wcap = reply;
        }
        if (type == 4 && verb(codec, node + i, 0xf000c, &reply)) {
            if ((reply & 16) && !pin_out) { pin_out = node + i; }
            if ((reply & 32) && !pin_in) { pin_in = node + i; }
        }
    }
    unsigned index = 0;
    if (!dac || !pin_out || !find_connection(codec, pin_out, dac, &index)) { return false; }
    hda.stage = "codec verbs";
    if ((dac_wcap & 4) &&
        (!verb(codec, (dac_wcap & 8) ? dac : group, 0xf0012, &reply) ||
         !verb(codec, dac, 0x3b000 | (reply & 127), &reply))) {
        return false;
    }
    if (!verb(codec, pin_out, 0x70100 | index, &reply) || !verb(codec, pin_out, 0x70740, &reply) ||
        !verb(codec, dac, 0x70610, &reply) || !verb(codec, dac, 0x20000 | FORMAT, &reply)) {
        return false;
    }
    configure_adc(codec, group, adc, adc_wcap, pin_in);
    return true;
}

static bool stop_stream(unsigned stream)
{
    if (!stream) { return true; }
    w8(stream, 0);
    fence();
    return wait_mask(stream, 2, 0);
}

static bool stop(void)
{
    if (virtio_output && !virtio_snd_stop()) { return false; }
    hda.streaming = false;
    hda.capturing = false;
    if (hda.pci.mmio) {
        if (!stop_stream(hda.stream) || !stop_stream(hda.rx_stream)) { return false; }
        w32(8, 0);
        fence();
        if (!wait_mask(8, 1, 0) || !qemu_pci_close(&hda.pci)) { return false; }
    }
    if (hda.ticket && !resource_release(hda.ticket)) { return false; }
    if (hda.dma && !page_free_run(hda.dma, DMA_PAGES)) { return false; }
    hda.dma = 0;
    hda.ticket = hda.stream = hda.rx_stream = 0;
    hda.used = hda.head = hda.next = 0;
    hda.rx_used = hda.rx_head = hda.rx_next = 0;
    hda.codec_adc = false;
    return true;
}

static bool start(uintptr_t dtb)
{
    uintptr_t config;
    hda.stage = "PCI setup";
    if (!mmu_enabled() || !timer_frequency() || hda.pci.ticket || !qemu_pci_find(dtb, 0x040300, &config) ||
        !qemu_pci_open(&hda.pci, "qemu-hda", config, BAR, APERTURE)) {
        return false;
    }
    w32(8, 0);
    fence();
    hda.stage = "reset assertion";
    if (!wait_mask(8, 1, 0)) { return false; }
    w32(8, 1);
    fence();
    hda.stage = "reset release";
    if (!wait_mask(8, 1, 1)) { return false; }
    uint64_t origin = timer_ticks(), limit = timer_frequency() / 4;
    unsigned codecs;
    do {
        codecs = r16(0x0e) & 0x7fff;
    } while (!codecs && timer_ticks() - origin < limit);
    hda.stage = "codec presence";
    if (!codecs) { return false; }
    unsigned caps = r16(0), input = (caps >> 8) & 15;
    hda.stage = "output stream";
    if (!(caps >> 12) || !configure_codec((unsigned)__builtin_ctz(codecs))) { return false; }
    hda.stage = "DMA allocation";
    if (!page_pool_alloc(PAGE_POOL_DMA, DMA_PAGES, (struct memory_range){0, PMM_ADDRESS_LIMIT}, &hda.dma)) {
        return false;
    }
    const struct resource_range range = {RESOURCE_DMA_MEMORY, 0, hda.dma, DMA_PAGES * PAGE_SIZE};
    hda.ticket = mmu_dma_buffer(hda.dma, DMA_PAGES * PAGE_SIZE) ? resource_acquire("qemu-hda-dma", &range, 1) : 0;
    if (!hda.ticket) { return false; }
    hda.stream = 0x80 + input * 0x20;
    hda.rx_stream = (input && hda.codec_adc) ? 0x80u : 0u;
    return true;
}

static bool arm_ring(unsigned stream, uint64_t bdl_addr, unsigned page_base)
{
    if (!stream || !hda.dma) { return false; }
    struct bdl *list = (void *)(uintptr_t)bdl_addr;
    for (unsigned i = 0; i < PERIODS; ++i) {
        list[i] = (struct bdl){hda.dma + (uint64_t)(page_base + i) * PAGE_SIZE, PERIOD_BYTES, 1};
    }
    memset((void *)(uintptr_t)(hda.dma + (uint64_t)page_base * PAGE_SIZE), 0, PERIODS * PERIOD_BYTES);
    fence();
    w8(stream, 1);
    fence();
    if (!wait_mask(stream, 1, 1)) { return false; }
    w8(stream, 0);
    fence();
    if (!wait_mask(stream, 1, 0)) { return false; }
    w8(stream + 3, 0x1c);
    w32(stream + 8, PERIODS * PERIOD_BYTES);
    w16(stream + 12, PERIODS - 1);
    w16(stream + 18, FORMAT);
    w32(stream + 24, (uint32_t)bdl_addr);
    w32(stream + 28, (uint32_t)(bdl_addr >> 32));
    return true;
}

static bool start_ring(void) { return arm_ring(hda.stream, hda.dma, 1); }

static bool start_rx_ring(void) { return arm_ring(hda.rx_stream, hda.dma + RX_BDL_OFFSET, 1 + PERIODS); }

static void fill(struct pcm_mix *m, unsigned index)
{
    int16_t *buffer = (void *)(uintptr_t)(hda.dma + (index + 1) * PAGE_SIZE);
    pcm_render(m, buffer, PERIOD_FRAMES);
    fence();
}

static void push_capture_period(unsigned period_idx)
{
    const unsigned char *src = (const void *)(uintptr_t)(hda.dma + (1 + PERIODS + period_idx) * PAGE_SIZE);
    if (hda.rx_used + PERIOD_BYTES > PCM_FIFO_BYTES) {
        unsigned drop = hda.rx_used + PERIOD_BYTES - PCM_FIFO_BYTES;
        hda.rx_head = (hda.rx_head + drop) % PCM_FIFO_BYTES;
        hda.rx_used -= drop;
        ++hda.rx_overruns;
    }
    unsigned tail = (hda.rx_head + hda.rx_used) % PCM_FIFO_BYTES;
    for (unsigned i = 0; i < PERIOD_BYTES; ++i) { hda.cap_fifo[(tail + i) % PCM_FIFO_BYTES] = src[i]; }
    hda.rx_used += PERIOD_BYTES;
}

static bool play(void)
{
    unsigned stream = hda.stream;
    enum { FRAMES = PCM_RATE / 2, PLAY_PERIODS = (FRAMES + PERIOD_FRAMES - 1) / PERIOD_FRAMES };
    struct pcm_mix mix = {0};
    if (!pcm_add_tone(&mix, 440, FRAMES, 800, 3200, 20000, 8192) ||
        !pcm_add_tone(&mix, 659, FRAMES, 1600, 3600, 16000, 24576) || !start_ring()) {
        return false;
    }
    for (unsigned i = 0; i < PERIODS; ++i) { fill(&mix, i); }
    w32(stream, (1u << 20) | 2);
    fence();
    uint64_t first = timer_ticks(), limit = 3 * timer_frequency();
    unsigned completed = 0, previous = 0;
    while (completed < PLAY_PERIODS) {
        if ((r8(stream + 3) & 0x18) || timer_ticks() - first >= limit) { return false; }
        unsigned current = r32(stream + 4) / PERIOD_BYTES;
        if (current >= PERIODS) { return false; }
        while (current != previous) {
            fill(&mix, previous);
            previous = (previous + 1) % PERIODS;
            ++completed;
        }
    }
    return true;
}

static bool run_duplex_test(void)
{
    if (!hda.rx_stream || !hda.codec_adc) {
        hda.stage = "capture codec/stream";
        return false;
    }
    struct pcm_mix mix = {0};
    enum { FRAMES = PCM_RATE / 4, PLAY_PERIODS = (FRAMES + PERIOD_FRAMES - 1) / PERIOD_FRAMES };
    if (!pcm_add_tone(&mix, 440, FRAMES, 400, 2000, 18000, 12288) || !start_ring() || !start_rx_ring()) {
        return false;
    }
    for (unsigned i = 0; i < PERIODS; ++i) { fill(&mix, i); }
    hda.rx_next = hda.rx_head = hda.rx_used = 0;
    hda.rx_periods = hda.rx_overruns = 0;
    hda.capturing = true;

    w32(hda.stream, (1u << 20) | 2);
    w32(hda.rx_stream, (2u << 20) | 2);
    fence();

    uint64_t first = timer_ticks(), limit = 3 * timer_frequency();
    unsigned tx_done = 0, tx_prev = 0;
    while ((tx_done < PLAY_PERIODS || hda.rx_periods < 3) && timer_ticks() - first < limit) {
        if ((r8(hda.stream + 3) & 0x18) || (r8(hda.rx_stream + 3) & 0x18)) { return false; }
        unsigned tx_cur = r32(hda.stream + 4) / PERIOD_BYTES;
        unsigned rx_cur = r32(hda.rx_stream + 4) / PERIOD_BYTES;
        if (tx_cur >= PERIODS || rx_cur >= PERIODS) { return false; }
        while (tx_cur != tx_prev) {
            fill(&mix, tx_prev);
            tx_prev = (tx_prev + 1) % PERIODS;
            ++tx_done;
        }
        while (hda.rx_next != rx_cur) {
            fence();
            push_capture_period(hda.rx_next);
            ++hda.rx_periods;
            hda.rx_next = (hda.rx_next + 1) % PERIODS;
        }
    }
    if (tx_done < PLAY_PERIODS || hda.rx_periods < 3 || hda.rx_used < PERIOD_BYTES) { return false; }
    int16_t captured[PERIOD_FRAMES * 2];
    if (!qemu_audio_read(captured, sizeof(captured))) { return false; }
    struct media_pcm_stats stats;
    return media_pcm_analyze(captured, PERIOD_FRAMES, &stats) && stats.frames == PERIOD_FRAMES;
}

bool qemu_audio_streaming(void) { return hda.streaming; }
size_t qemu_audio_room(void) { return hda.streaming ? sizeof(hda.fifo) - hda.used : 0; }
bool qemu_audio_capturing(void) { return hda.capturing; }
size_t qemu_audio_capture_avail(void) { return hda.capturing ? hda.rx_used : 0; }

bool qemu_audio_write(const void *data, size_t bytes)
{
    if (!hda.streaming || bytes % 4 || bytes > qemu_audio_room()) { return false; }
    const unsigned char *src = data;
    unsigned tail = (hda.head + hda.used) % PCM_FIFO_BYTES;
    for (size_t i = 0; i < bytes; ++i) { hda.fifo[(tail + i) % PCM_FIFO_BYTES] = src[i]; }
    hda.used += (unsigned)bytes;
    return true;
}

bool qemu_audio_read(void *data, size_t bytes)
{
    if (!hda.capturing || !data || !bytes || (bytes % 4u) || bytes > hda.rx_used) { return false; }
    unsigned char *dst = data;
    for (size_t i = 0; i < bytes; ++i) { dst[i] = hda.cap_fifo[(hda.rx_head + i) % PCM_FIFO_BYTES]; }
    hda.rx_head = (hda.rx_head + (unsigned)bytes) % PCM_FIFO_BYTES;
    hda.rx_used -= (unsigned)bytes;
    return true;
}

bool qemu_audio_capture_start(void)
{
    if (hda.capturing) { return true; }
    if (virtio_output) {
        hda.rx_head = hda.rx_used = 0;
        hda.rx_periods = hda.rx_overruns = 0;
        hda.capturing = virtio_snd_capture_start();
        return hda.capturing;
    }
    if (!hda.pci.mmio || !hda.rx_stream || !hda.codec_adc || !start_rx_ring()) { return false; }
    hda.rx_next = hda.rx_head = hda.rx_used = 0;
    hda.rx_periods = hda.rx_overruns = 0;
    hda.capturing = true;
    w32(hda.rx_stream, (2u << 20) | 2);
    fence();
    return true;
}

bool qemu_audio_capture_stop(void)
{
    if (!hda.capturing) { return true; }
    hda.capturing = false;
    if (virtio_output) { return virtio_snd_capture_stop(); }
    return stop_stream(hda.rx_stream);
}

bool qemu_audio_info_snapshot(uint32_t *streaming, uint32_t *capturing, uint32_t *tx_room, uint32_t *rx_avail)
{
    if (streaming) { *streaming = hda.streaming ? 1u : 0u; }
    if (capturing) { *capturing = hda.capturing ? 1u : 0u; }
    if (tx_room) { *tx_room = (uint32_t)qemu_audio_room(); }
    if (rx_avail) { *rx_avail = (uint32_t)qemu_audio_capture_avail(); }
    return true;
}

void qemu_audio_service(void)
{
    if (virtio_output) {
        virtio_snd_service(virtio_fill, NULL, virtio_capture, NULL);
        return;
    }
    if (null_output && hda.streaming) {
        uint64_t now = timer_ticks(), period = timer_frequency() * PERIOD_FRAMES / 48000;
        if (period && now >= null_due) {
            uint64_t periods = (now - null_due) / period + 1;
            uint64_t available = hda.used / PERIOD_BYTES;
            unsigned count = periods > available ? hda.used : (unsigned)periods * PERIOD_BYTES;
            hda.head = (hda.head + count) % PCM_FIFO_BYTES;
            hda.used -= count;
            hda.periods += periods;
            hda.underruns += periods > available ? periods - available : 0;
            null_due += periods * period;
        }
        return;
    }
    if (hda.streaming) {
        unsigned current = r32(hda.stream + 4) / PERIOD_BYTES;
        if ((r8(hda.stream + 3) & 0x18) || current >= PERIODS) {
            (void)stop();
            return;
        }
        while (hda.next != current) {
            unsigned count = hda.used < PERIOD_BYTES ? hda.used : PERIOD_BYTES;
            unsigned char *out = (void *)(uintptr_t)(hda.dma + (hda.next + 1) * PAGE_SIZE);
            for (unsigned i = 0; i < count; ++i) { out[i] = hda.fifo[(hda.head + i) % PCM_FIFO_BYTES]; }
            memset(out + count, 0, PERIOD_BYTES - count);
            fence();
            hda.head = (hda.head + count) % PCM_FIFO_BYTES;
            hda.used -= count;
            ++hda.periods;
            hda.underruns += count < PERIOD_BYTES;
            hda.next = (hda.next + 1) % PERIODS;
        }
    }
    if (hda.capturing) {
        unsigned current = r32(hda.rx_stream + 4) / PERIOD_BYTES;
        if ((r8(hda.rx_stream + 3) & 0x18) || current >= PERIODS) {
            (void)qemu_audio_capture_stop();
            return;
        }
        while (hda.rx_next != current) {
            fence();
            push_capture_period(hda.rx_next);
            ++hda.rx_periods;
            hda.rx_next = (hda.rx_next + 1) % PERIODS;
        }
    }
}

bool qemu_audio_command(const char *line, uintptr_t dtb)
{
    if (qemu_command_is(line, "audio devices")) {
        console_write(
            null_output         ? "Audio output=null (timed diagnostic sink)\n"
                : virtio_output ? "Audio output=virtio\n"
                                : "Audio output=hda\n");
        console_write(virtio_snd_present() ? "Outputs: hda, null, virtio\n" : "Outputs: hda, null\n");
        return true;
    }
    if (qemu_command_is(line, "audio select null") || qemu_command_is(line, "audio select hda") ||
        qemu_command_is(line, "audio select virtio")) {
        bool virtio = qemu_command_is(line, "audio select virtio");
        if (!stop()) {
            console_write("Audio output switch refused; DMA still owned.\n");
            return true;
        }
        if (virtio && !virtio_snd_present()) {
            console_write("No virtio-snd device.\n");
            return true;
        }
        null_output = qemu_command_is(line, "audio select null");
        virtio_output = virtio;
        console_write(
            null_output  ? "Audio output selected: null.\n"
                : virtio ? "Audio output selected: virtio.\n"
                         : "Audio output selected: hda.\n");
        return true;
    }
    if (qemu_command_is(line, "audio on")) {
        if (hda.streaming) {
            console_write("HDA stream already ready.\n");
            return true;
        }
        if (null_output) {
            hda.streaming = true;
            hda.periods = hda.underruns = 0;
            hda.used = hda.head = 0;
            null_due = timer_ticks() + timer_frequency() * PERIOD_FRAMES / 48000;
            console_write("Null audio stream ready at 48000 Hz stereo PCM.\n");
            return true;
        }
        if (virtio_output) {
            hda.used = hda.head = 0;
            hda.streaming = virtio_snd_start(virtio_fill, NULL);
            console_write(
                hda.streaming ? "VirtIO sound stream ready at 48000 Hz stereo PCM.\n"
                              : "VirtIO sound streaming unavailable.\n");
            return true;
        }
        if ((!hda.pci.ticket && !start(dtb)) || !start_ring()) {
            (void)stop();
            console_write("HDA streaming unavailable.\n");
            return true;
        }
        hda.next = 0;
        hda.periods = hda.underruns = 0;
        hda.streaming = true;
        w32(hda.stream, (1u << 20) | 2);
        fence();
        console_write("HDA stream ready at 48000 Hz stereo PCM.\n");
        return true;
    }
    if (qemu_command_is(line, "audio cap on") && virtio_output) {
        console_write(
            qemu_audio_capture_start() ? "VirtIO sound capture ready at 48000 Hz stereo PCM.\n"
                                       : "VirtIO sound capture unavailable.\n");
        return true;
    }
    if (qemu_command_is(line, "audio cap off") && virtio_output) {
        console_write(
            qemu_audio_capture_stop() ? "VirtIO sound capture stopped.\n" : "VirtIO sound capture stop failed.\n");
        return true;
    }
    if (qemu_command_is(line, "audio cap on")) {
        if (null_output) {
            console_write("Null audio capture unavailable.\n");
            return true;
        }
        if (!hda.pci.ticket && !start(dtb)) {
            (void)stop();
            console_write("HDA capture unavailable.\n");
            return true;
        }
        if (!qemu_audio_capture_start()) {
            if (!hda.streaming) { (void)stop(); }
            console_write("HDA capture unavailable (requires duplex codec).\n");
            return true;
        }
        console_write("HDA capture ready at 48000 Hz stereo PCM.\n");
        return true;
    }
    if (qemu_command_is(line, "audio cap off")) {
        bool ok = qemu_audio_capture_stop();
        if (!hda.streaming) { ok = stop() && ok; }
        console_write(ok ? "HDA capture stopped.\n" : "HDA capture stop failed.\n");
        return true;
    }
    if (qemu_command_is(line, "audio off")) {
        console_write(
            stop() ? (null_output         ? "Null audio stream stopped.\n"
                          : virtio_output ? "VirtIO sound stream stopped.\n"
                                          : "HDA stream stopped.\n")
                   : "HDA DMA still owned.\n");
        return true;
    }
    if (qemu_command_is(line, "audio info") && virtio_output) {
        struct virtio_snd_stats s;
        virtio_snd_stats(&s);
        console_write(s.streaming ? "VirtIO stream up periods=" : "VirtIO stream down periods=");
        console_u64(s.periods);
        console_write(" underruns=");
        console_u64(s.underruns);
        console_write(" errors=");
        console_u64(s.errors);
        console_write(" queued=");
        console_u64(hda.used);
        console_write(" cap=");
        console_write(s.capturing ? "on" : "off");
        console_write(" rx_periods=");
        console_u64(s.rx_periods);
        console_write(" rx_avail=");
        console_u64(hda.rx_used);
        console_write(" streams=");
        console_u64(s.streams);
        console_write("\n");
        return true;
    }
    if (qemu_command_is(line, "audio info")) {
        console_write(
            null_output ? (hda.streaming ? "Null stream up periods=" : "Null stream down periods=")
                        : (hda.streaming ? "HDA stream up periods=" : "HDA stream down periods="));
        console_u64(hda.periods);
        console_write(" underruns=");
        console_u64(hda.underruns);
        console_write(" queued=");
        console_u64(hda.used);
        console_write(" cap=");
        console_write(hda.capturing ? "on" : "off");
        console_write(" rx_periods=");
        console_u64(hda.rx_periods);
        console_write(" rx_avail=");
        console_u64(hda.rx_used);
        console_write("\n");
        return true;
    }
    bool duplex = qemu_command_is(line, "audiotest duplex");
    if (!duplex && !qemu_command_is(line, "audiotest")) { return false; }
    if (null_output) {
        console_write("Select hda for the DMA playback test.\n");
        return true;
    }
    if (hda.pci.ticket) {
        console_write("Audio controller still owned after a failure.\n");
        return true;
    }
    bool initialized = start(dtb);
    bool passed = initialized && (duplex ? run_duplex_test() : play());
    if (!initialized) {
        console_write("HDA failure at ");
        console_write(hda.stage);
        console_write(".\n");
    }
    bool clean = stop();
    if (duplex) {
        console_write(
            passed && clean   ? "PASS: HDA full-duplex playback and capture verified through TX/RX DMA rings.\n"
                : initialized ? "HDA full-duplex test failed.\n"
                              : "HDA initialization failed.\n");
    } else {
        console_write(
            passed && clean   ? "PASS: HDA played a stereo mix through the DMA ring.\n"
                : initialized ? "HDA DMA playback failed.\n"
                              : "HDA initialization failed.\n");
    }
    return true;
}
