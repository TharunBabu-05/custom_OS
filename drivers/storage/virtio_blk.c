/* Modern virtio-mmio split queue, one outstanding request.
 * Queue/bounce buffers stay in reserved kernel BSS, even after a timeout. */
#include "block.h"
#include "block_queue.h"
#include "console.h"
#include "cpu.h"
#if defined(__riscv)
#define VIRTIO_BASE 0x10001000UL
#define VIRTIO_STRIDE 0x1000
#define VIRTIO_SLOTS 8
static inline void io_barrier(void) { __asm__ volatile("fence iorw, iorw" ::: "memory"); }
#else
#include "wifi.h"
#include "xhci_test.h"
#include "smp.h"
#include "irq.h"
#define VIRTIO_BASE 0x0a000000UL
#define VIRTIO_STRIDE 0x200
#define VIRTIO_SLOTS 32
static inline void io_barrier(void) { __asm__ volatile("dsb sy" ::: "memory"); }
#endif
struct descriptor {
    uint64_t address;
    uint32_t length;
    uint16_t flags, next;
};
struct available {
    uint16_t flags, index, ring[8], event;
};
struct used {
    uint16_t flags, index;
    struct {
        uint32_t id, length;
    } ring[8];
    uint16_t event;
};
static struct descriptor descriptors[8] __attribute__((aligned(16)));
static volatile struct available avail __attribute__((aligned(2)));
static volatile struct used used __attribute__((aligned(4)));
static struct {
    uint32_t type, reserved;
    uint64_t sector;
} request __attribute__((aligned(16)));
static volatile unsigned char bounce[BLOCK_MAX_BATCH_SECTORS * 512] __attribute__((aligned(16)));
static volatile unsigned char completion;
static uintptr_t base;
static struct block_queue request_queue;
static bool ready, writable;
static uint32_t discard_limit, discard_alignment;
static uint64_t attached_capacity;
static bool attached_writable;
#if !defined(__riscv)
enum { REQUEST_HISTORY = 8 };
struct request_outcome {
    uint64_t sequence, lba;
    unsigned opcode;
    enum block_result initial, result;
    bool retried;
};
static struct request_outcome recent_requests[REQUEST_HISTORY], last_recovery;
#endif
static struct {
    uint64_t submitted, completed, failed, cancelled, retries, restarts;
    uint64_t last_lba;
    unsigned last_opcode;
    enum block_result initial, result;
} diagnostics;
#if !defined(__riscv)
static bool usb_backend;
static struct irq_peripheral_route block_route;
static uint64_t completion_irqs;
#endif
static uint32_t rd(unsigned offset)
{
    uint32_t value = *(volatile uint32_t *)(base + offset);
    io_barrier();
    return value;
}
static void wr(unsigned offset, uint32_t value)
{
    io_barrier();
    *(volatile uint32_t *)(base + offset) = value;
}
static void address(unsigned offset, uintptr_t value)
{
    wr(offset, (uint32_t)value);
    wr(offset + 4, (uint32_t)(value >> 32));
}
#if !defined(__riscv)
static bool block_irq_ack(void *context)
{
    (void)context;
    uint32_t irq = rd(0x60);
    if (irq) { wr(0x64, irq); }
    if (irq & 1u) { ++completion_irqs; }
    return true;
}

static void enable_block_irq(void)
{
    if (block_route.ticket || !irq_timer_running()) { return; }
    unsigned id = 48 + (unsigned)((base - VIRTIO_BASE) / VIRTIO_STRIDE);
    (void)irq_peripheral_open(&block_route, "virtio-blk", id, false, block_irq_ack, NULL, NULL);
}
#endif
enum {
    BLK_IN = 0,
    BLK_OUT = 1,
    BLK_FLUSH = 4,
    BLK_DISCARD = 11,
    FEAT_RO = 1u << 5,
    FEAT_FLUSH = 1u << 9,
    FEAT_DISCARD = 1u << 13
};
static bool initialize(uint64_t *capacity);

static bool restart(void)
{
    uint64_t capacity;
    if (!attached_capacity || !initialize(&capacity) || capacity != attached_capacity ||
        writable != attached_writable) {
        ready = false;
        return false;
    }
    ++diagnostics.restarts;
    ready = true;
    return true;
}

struct blk_completion {
    uint16_t previous;
    unsigned type, count;
    unsigned char status;
    bool valid;
};

static void validate_completion(unsigned cpu, void *context)
{
    (void)cpu;
    struct blk_completion *done = context;
    io_barrier();
    done->status = completion;
    unsigned expected = done->type == BLK_IN && !done->status ? done->count * 512 + 1 : 1;
    done->valid = used.index == (uint16_t)(done->previous + 1) && used.ring[done->previous % 8].id == 0 &&
        used.ring[done->previous % 8].length >= expected && done->status <= 2;
}

static enum block_result
transfer_once(unsigned type, uint64_t lba, const unsigned char *input, unsigned char *output, unsigned count)
{
    if (!ready) { return BLOCK_NOT_READY; }
    request.type = type;
    request.reserved = 0;
    request.sector = lba;
    completion = 0xff;
    if (input) {
        for (unsigned i = 0; i < count * 512; ++i) { bounce[i] = input[i]; }
    }
    descriptors[0] = (struct descriptor){(uintptr_t)&request, sizeof(request), 1, type == BLK_FLUSH ? 2 : 1};
    descriptors[1] =
        (struct descriptor){(uintptr_t)bounce, type == BLK_DISCARD ? 16u : count * 512, type == BLK_IN ? 3 : 1, 2};
    descriptors[2] = (struct descriptor){(uintptr_t)&completion, 1, 2, 0};
    uint16_t previous = used.index, index = avail.index;
#if !defined(__riscv)
    enable_block_irq();
    uint64_t flags;
    __asm__ volatile("mrs %0, daif" : "=r"(flags));
    bool interrupt_wait = block_route.bound && !(flags & 0x80) && irq_timer_running();
    if (interrupt_wait) { flags = irq_save(); }
    avail.flags = interrupt_wait ? 0 : 1;
#endif
    avail.ring[index % 8] = 0;
    io_barrier();
    avail.index = (uint16_t)(index + 1);
    io_barrier();
    wr(0x50, 0);
    uint64_t start = timer_ticks(), hz = timer_frequency();
    /* A flush may drain dirty host storage, as with USB SYNCHRONIZE CACHE.
     * Keep the ordinary transfer deadline and bound flushes separately. */
    uint64_t wait = hz * (type == BLK_FLUSH ? 30 : 2);
    while (used.index == previous) {
        if (timer_ticks() - start >= wait) {
            ready = false;
            wr(0x70, rd(0x70) | 128);
#if !defined(__riscv)
            if (interrupt_wait) { irq_restore(flags); }
#endif
            return BLOCK_TIMEOUT;
        }
#if !defined(__riscv)
        if (interrupt_wait) { irq_idle_wait(flags, start + wait, true); }
#endif
    }
    io_barrier();
#if !defined(__riscv)
    if (interrupt_wait) { irq_restore(flags); }
#endif
    uint32_t irq = rd(0x60);
    if (irq) { wr(0x64, irq); }
    struct blk_completion done = {.previous = previous, .type = type, .count = count};
#if !defined(__riscv)
    if (!smp_io_complete(SMP_IO_BLOCK, validate_completion, &done))
#endif
    {
        validate_completion(0, &done);
    }
    if (!done.valid) {
        ready = false;
        return BLOCK_IO;
    }
    if (done.status) { return done.status == 2 ? BLOCK_UNSUPPORTED : BLOCK_IO; }
    if (output) {
        for (unsigned i = 0; i < count * 512; ++i) { output[i] = bounce[i]; }
    }
    return BLOCK_OK;
}

static enum block_result
transfer_range(unsigned type, uint64_t lba, const unsigned char *input, unsigned char *output, unsigned count)
{
    if (!count || count > BLOCK_MAX_BATCH_SECTORS) { return BLOCK_ARGUMENT; }
    ++diagnostics.submitted;
    diagnostics.last_opcode = type;
    diagnostics.last_lba = lba;
    enum block_result result = transfer_once(type, lba, input, output, count);
    diagnostics.initial = result;
    bool retried =
        type == BLK_IN && (result == BLOCK_TIMEOUT || result == BLOCK_IO || result == BLOCK_NOT_READY) && restart();
    if (retried) {
        ++diagnostics.retries;
        result = transfer_once(type, lba, input, output, count);
    }
    diagnostics.result = result;
    if (result == BLOCK_OK) {
        ++diagnostics.completed;
    } else if (result == BLOCK_TIMEOUT || result == BLOCK_NOT_READY) {
        ++diagnostics.cancelled;
    } else {
        ++diagnostics.failed;
    }
#if !defined(__riscv)
    uint64_t sequence = diagnostics.submitted;
    struct request_outcome outcome = {sequence, lba, type, diagnostics.initial, result, retried};
    recent_requests[(sequence - 1) % REQUEST_HISTORY] = outcome;
    if (retried || result != BLOCK_OK) { last_recovery = outcome; }
#endif
    return result;
}

static enum block_result read_sector(void *context, uint64_t lba, unsigned char *data)
{
    (void)context;
    return transfer_range(BLK_IN, lba, NULL, data, 1);
}

static enum block_result write_sector(void *context, uint64_t lba, const unsigned char *data)
{
    (void)context;
    return transfer_range(BLK_OUT, lba, data, NULL, 1);
}
static enum block_result read_batch(void *context, uint64_t lba, unsigned char *data, unsigned count)
{
    (void)context;
    return transfer_range(BLK_IN, lba, NULL, data, count);
}
static enum block_result write_batch(void *context, uint64_t lba, const unsigned char *data, unsigned count)
{
    (void)context;
    return transfer_range(BLK_OUT, lba, data, NULL, count);
}
static enum block_result flush_sectors(void *context)
{
    (void)context;
    return transfer_range(BLK_FLUSH, 0, NULL, NULL, 1);
}
static enum block_result discard_sectors(void *context, uint64_t lba, unsigned sectors)
{
    (void)context;
    if (!discard_limit || !discard_alignment || lba % discard_alignment || sectors % discard_alignment) {
        return BLOCK_UNSUPPORTED;
    }
    while (sectors) {
        unsigned count = sectors < discard_limit ? sectors : discard_limit;
        unsigned char range[512] = {0};
        for (unsigned i = 0; i < 8; ++i) { range[i] = (unsigned char)(lba >> (i * 8)); }
        for (unsigned i = 0; i < 4; ++i) { range[8 + i] = (unsigned char)(count >> (i * 8)); }
        enum block_result r = transfer_range(BLK_DISCARD, 0, range, NULL, 1);
        if (r != BLOCK_OK) { return r; }
        lba += count;
        sectors -= count;
    }
    return BLOCK_OK;
}
static bool initialize(uint64_t *capacity)
{
    ready = false;
    discard_limit = 0;
    discard_alignment = 1;
    if (rd(4) != 2) { return false; }
    /* Reset acknowledgement is the boundary before queue DMA memory is reused. */
    wr(0x70, 0);
    uint64_t start = timer_ticks(), limit = timer_frequency();
    while (rd(0x70) != 0) {
        if (timer_ticks() - start >= limit) { return false; }
    }
    wr(0x70, 1);
    wr(0x70, 3);
    wr(0x14, 1);
    if (!(rd(0x10) & 1)) { return false; }
    wr(0x14, 0);
    uint32_t low = rd(0x10);
    uint32_t features = low & FEAT_RO;
    writable = !(low & FEAT_RO) && (low & FEAT_FLUSH);
    if (writable) { features |= FEAT_FLUSH | (low & FEAT_DISCARD); }
    wr(0x24, 0);
    wr(0x20, features);
    wr(0x24, 1);
    wr(0x20, 1);
    wr(0x70, 11);
    if (!(rd(0x70) & 8)) { return false; }
    wr(0x30, 0);
    if (rd(0x34) < 8 || rd(0x44)) { return false; }
    wr(0x38, 8);
    avail.flags = 1;
    avail.index = 0;
    used.index = 0;
    address(0x80, (uintptr_t)descriptors);
    address(0x90, (uintptr_t)&avail);
    address(0xa0, (uintptr_t)&used);
    wr(0x44, 1);
    wr(0x70, 15);
    *capacity = 0;
    bool stable = false;
    for (unsigned i = 0; i < 8; ++i) {
        uint32_t generation = rd(0xfc);
        uint32_t lo = rd(0x100), hi = rd(0x104);
        uint32_t limit = 0, segments = 0, alignment = 1;
        if (features & FEAT_DISCARD) {
            limit = rd(0x124);
            segments = rd(0x128);
            alignment = rd(0x12c);
        }
        if (rd(0xfc) == generation) {
            *capacity = (uint64_t)hi << 32 | lo;
            stable = true;
            if (!alignment) { alignment = 1; }
            if (segments && alignment <= 8 && !(8 % alignment)) {
                discard_alignment = alignment;
                discard_limit = limit - limit % alignment;
            }
            break;
        }
    }
    return stable && *capacity && *capacity <= UINT64_MAX / 512;
}

bool platform_storage_attach(struct block_device *device, uintptr_t dtb)
{
    (void)dtb;
    if (base) { return false; }
    for (unsigned i = 0; i < VIRTIO_SLOTS; ++i) {
        uintptr_t candidate = VIRTIO_BASE + i * VIRTIO_STRIDE;
        volatile uint32_t *regs = (volatile uint32_t *)candidate;
        if (regs[0] == 0x74726976 && regs[2] == 2) {
            base = candidate;
            break;
        }
    }
#if defined(__riscv)
    if (!base) { return false; }
#else
    if (!base) {
        usb_backend = true;
        return usb_storage_attach(device);
    }
#endif
    uint64_t capacity;
    if (!initialize(&capacity)) { return false; }
    attached_capacity = capacity;
    attached_writable = writable;
    *device = (struct block_device){
        .name = "qemu-virtio-blk",
        .sectors = capacity,
        .capacity_known = true,
        .read = read_sector,
        .read_batch = read_batch,
        .batch_sectors = BLOCK_MAX_BATCH_SECTORS};
    if (writable) {
        device->write = write_sector;
        device->write_batch = write_batch;
        device->flush = flush_sectors;
    }
    if (discard_limit) { device->discard = discard_sectors; }
    block_queue_attach(&request_queue, device);
    ready = true;
    return true;
}
enum block_result platform_storage_quiesce(void)
{
#if !defined(__riscv)
    enum block_result usb = xhci_storage_quiesce();
    if (usb != BLOCK_OK) { return usb; }
#endif
    if (!base) { return BLOCK_OK; }
    ready = false;
    wr(0x70, 0);
    uint64_t start = timer_ticks(), limit = timer_frequency();
    do {
        if (rd(0x70) == 0) {
#if !defined(__riscv)
            if (!irq_peripheral_close(&block_route, true)) { return BLOCK_IO; }
#endif
            return BLOCK_OK;
        }
    } while (timer_ticks() - start < limit);
    return BLOCK_TIMEOUT;
}
#if !defined(__riscv)
static void request_info(const char *prefix, const struct request_outcome *request)
{
    console_write(prefix);
    console_u64(request->sequence);
    console_write(" opcode=");
    console_u64(request->opcode);
    console_write(" lba=");
    console_u64(request->lba);
    console_write(" retried=");
    console_write(request->retried ? "yes" : "no");
    console_write(" initial=");
    console_write(block_error(request->initial));
    console_write(" result=");
    console_write(block_error(request->result));
    console_write("\n");
}

void platform_storage_info(void)
{
    if (usb_backend) {
        usb_storage_info();
        return;
    }
    console_write("QEMU virtio-mmio block: ");
    console_write(
        ready ? (writable ? "ready (flush supported)" : "ready (read-only driver)")
              : "not attached / no suitable device");
    console_write("\nMMIO base=");
    console_hex(base);
    console_write("\n");
    console_write("VirtIO block requests=");
    console_u64(diagnostics.submitted);
    console_write(" completed=");
    console_u64(diagnostics.completed);
    console_write(" failed=");
    console_u64(diagnostics.failed);
    console_write(" cancelled=");
    console_u64(diagnostics.cancelled);
    console_write(" retries=");
    console_u64(diagnostics.retries);
    console_write(" restarts=");
    console_u64(diagnostics.restarts);
    console_write(" last_opcode=");
    console_u64(diagnostics.last_opcode);
    console_write(" last_lba=");
    console_u64(diagnostics.last_lba);
    console_write(" initial=");
    console_write(block_error(diagnostics.initial));
    console_write(" result=");
    console_write(block_error(diagnostics.result));
    console_write("\n");
    console_write("VirtIO block queue submitted=");
    console_u64(request_queue.stats.submitted);
    console_write(" completed=");
    console_u64(request_queue.stats.completed);
    console_write(" flushes=");
    console_u64(request_queue.stats.flushes);
    console_write(" irq_completions=");
    console_u64(completion_irqs);
    console_write(" fua_writes=");
    console_u64(request_queue.stats.fua_writes);
    console_write("\n");
    uint64_t first = diagnostics.submitted > REQUEST_HISTORY ? diagnostics.submitted - REQUEST_HISTORY : 0;
    for (uint64_t i = first; i < diagnostics.submitted; ++i) {
        request_info("VirtIO block request ", &recent_requests[i % REQUEST_HISTORY]);
    }
    if (last_recovery.sequence) { request_info("VirtIO block last recovery ", &last_recovery); }
}
bool virtio_block_diagnostic(void)
{
    if (!attached_capacity) { return false; }
    unsigned char bytes[512];
    return read_sector(NULL, attached_capacity - 1, bytes) == BLOCK_OK;
}
void platform_wifi_probe(void) { console_write("No Pi Wi-Fi SDIO device on QEMU virt.\n"); }
void platform_wifi_init(uintptr_t dtb)
{
    (void)dtb;
    console_write("No Pi Wi-Fi SDIO device on QEMU virt; WPA3 association unavailable.\n");
}
void platform_wifi_status(void) { console_write("No live Pi SDIO transport on QEMU virt.\n"); }
void platform_wifi_cores(void) { console_write("No Pi Wi-Fi cores on QEMU virt; use the Pi header build.\n"); }
void platform_wifi_load(void)
{ console_write("No Pi Wi-Fi firmware target on QEMU virt; wififiles can verify the boot assets.\n"); }
void platform_wifi_start(void) { console_write("No Pi Wi-Fi firmware CPU on QEMU virt; startup unavailable.\n"); }
void platform_wifi_control(void) { console_write("No Pi Wi-Fi control channel on QEMU virt; queries unavailable.\n"); }
void platform_wifi_caps(void) { console_write("No Pi Wi-Fi capabilities on QEMU virt; query unavailable.\n"); }
void platform_wifi_prepare(const char *country)
{
    (void)country;
    console_write("No Pi Wi-Fi regulatory target on QEMU virt; preparation unavailable.\n");
}
void platform_wifi_scan(void) { console_write("No Pi Wi-Fi radio on QEMU virt; scanning unavailable.\n"); }
void platform_wifi_target(const char *ssid)
{
    (void)ssid;
    console_write("No Pi Wi-Fi radio on QEMU virt; target check unavailable.\n");
}
void platform_wifi_auth_prepare(const char *ssid)
{
    (void)ssid;
    console_write("No Pi Wi-Fi radio on QEMU virt; firmware auth-policy check unavailable.\n");
}
void platform_wifi_join_probe(const char *ssid)
{
    (void)ssid;
    console_write("No Pi Wi-Fi radio on QEMU virt; external-SAE join probe unavailable.\n");
}
void platform_wifi_sae_probe(const char *ssid)
{
    (void)ssid;
    console_write("No Pi Wi-Fi radio on QEMU virt; SAE commit probe unavailable. No password requested.\n");
}
void platform_wifi_sae_auth(const char *ssid)
{
    (void)ssid;
    console_write("No Pi Wi-Fi radio on QEMU virt; SAE confirm test unavailable. No password requested.\n");
}
void platform_wifi_assoc(const char *ssid)
{
    (void)ssid;
    console_write("No Pi Wi-Fi radio on QEMU virt; association probe unavailable. No password requested.\n");
}
void platform_wifi_dhcp(const char *ssid)
{
    (void)ssid;
    console_write("No Pi Wi-Fi radio on QEMU virt; DHCP probe unavailable. No password requested.\n");
}
void platform_wifi_ping(const char *ssid)
{
    (void)ssid;
    console_write("No Pi Wi-Fi radio on QEMU virt; gateway ping unavailable. No password requested.\n");
}
void platform_wifi_connect(const char *ssid)
{
    (void)ssid;
    console_write("No Pi Wi-Fi radio on QEMU virt; live session unavailable. No password requested.\n");
}
void platform_wifi_background(const char *ssid)
{
    (void)ssid;
    console_write("No Pi Wi-Fi radio on QEMU virt; background session unavailable. No password requested.\n");
}
void platform_network_ping(const char *target)
{
    (void)target;
    console_write("No background Wi-Fi session.\n");
}
void platform_network_renew(void) { console_write("No background Wi-Fi session.\n"); }
void platform_network_info(void) { console_write("No live Pi Wi-Fi DHCP lease on QEMU virt.\n"); }
#endif
