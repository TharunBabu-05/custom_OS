#ifndef OUROS_OURHV_INTERNAL_H
#define OUROS_OURHV_INTERNAL_H
#include "ourhv_abi.h"
#include "ourhv_context.h"
#include "fpsimd.h"
#include "fat32.h"
#include "ramfs.h"
#include "smp_lock.h"

enum {
    HV_VMS = 4,
    HV_SLOTS = 12,
    HV_PAGES = 16384,
    HV_TABLES = 128,
    HV_EVENTS = 16,
    HV_QUEUE_MAX = 32,
    HV_NET_RX_FIFO = 8
};
struct hv_page {
    uint64_t physical, *descriptor;
    bool dirty;
};
struct hv_slot {
    uint64_t ipa;
    unsigned first, count, rights;
};
struct hv_memory {
    struct hv_slot slots[HV_SLOTS];
    struct hv_page *pages;
    unsigned capacity;
    uint64_t tables[HV_TABLES];
    unsigned used, slot_count, table_count;
};

struct hv_gic {
    uint64_t enabled, pending, active;
    uint32_t distributor, interface, priority_mask;
    uint8_t priority[64];
};
struct hv_queue {
    uint64_t desc, avail, used;
    uint16_t count, available, completed;
    uint8_t ready;
};
struct hv_virtio {
    struct hv_queue queue[2];
    uint32_t driver_features[2], dev_select, drv_select, selector, status, interrupt;
};
struct hv_network {
    struct hv_virtio device;
    uint8_t rx[HV_FRAME_MAX], tx[HV_FRAME_MAX];
    uint8_t rx_fifo[HV_NET_RX_FIFO][HV_FRAME_MAX];
    unsigned rx_fifo_sizes[HV_NET_RX_FIFO];
    unsigned rx_fifo_head, rx_fifo_count;
    unsigned rx_size, rx_copied, tx_size, tx_copied;
    bool enabled, uplink;
};
struct hv_vm {
    uint64_t token, owner, clock_base, disk, disk_bytes, pty[2], lost, network_peer;
    struct hv_context regs;
    struct hv_context secondary_regs;
    struct fp_state fp[2];
    bool fp_used[2];
    struct hv_memory mem;
    struct hv_gic gic;
    struct hv_gic secondary_gic;
    struct hv_virtio dev[2];
    struct hv_network network;
    struct hv_virtio rng;
    bool rng_enabled;
    struct fat32_extent disk_extent;
    struct uos_hv_event events[HV_EVENTS];
    unsigned event_at, event_count;
    uint32_t uart_control, uart_format, uart_mask, uart_integer, uart_fraction;
    unsigned char uart_input;
    bool uart_pending;
    struct smp_lock lock;
    volatile bool stop_workers;
    bool running, started, halted, secondary_online, disk_read_only;
    unsigned next_cpu, page_limit, cpu_limit, device_limit, overlay_capacity, group_weight;
    uint64_t group_usec;
    uint64_t smp_rounds, concurrent_pairs, worker_slices;
    uint8_t sgi_sources[2][16];
    char disk_path[RAMFS_PATH_MAX];
    char overlay_path[RAMFS_PATH_MAX];
    struct hv_overlay *overlay;
};
size_t hv_build_fdt(void *, size_t, uint64_t memory, uint64_t bytes, bool shell, unsigned cpus, unsigned devices);
bool hv_memory_init(struct hv_memory *);
void hv_memory_destroy(struct hv_memory *);
bool hv_map(struct hv_memory *, uint64_t ipa, unsigned pages, unsigned rights);
struct hv_page *hv_page_at(struct hv_memory *, uint64_t ipa, unsigned *rights);
bool hv_guest_range(struct hv_memory *, uint64_t ipa, size_t bytes, bool write);
bool hv_memory_copy(struct hv_memory *, uint64_t ipa, void *, size_t, bool write, bool privileged);
bool hv_write_fault(struct hv_memory *, uint64_t ipa);
unsigned hv_merge_memory(struct hv_memory *a, struct hv_memory *b, unsigned limit);
bool hv_mmio_reserved(uint64_t first, uint64_t end);
bool hv_data_path(const char *path);
unsigned hv_gic_irq(const struct hv_gic *);
bool hv_gic_mmio(struct hv_gic *, uint64_t ipa, bool write, uint32_t *value);
void hv_devices_poll(struct hv_vm *);
bool hv_device_mmio(struct hv_vm *, uint64_t ipa, bool write, uint32_t *value);
enum fs_result hv_network_call(struct hv_vm *, struct uos_hv_call *);
bool hv_network_valid(struct hv_vm *);
bool hv_devices_valid(struct hv_vm *);
bool hv_attach_disk(struct hv_vm *, const char *path);
bool hv_attach_overlay(struct hv_vm *, const char *base, const char *overlay);
bool hv_disk_digest(struct hv_vm *, bool base, unsigned char hash[32]);
bool hv_disk_flush(struct hv_vm *);
bool hv_disk_read(struct hv_vm *, uint64_t sector, unsigned char *);
void hv_detach_disk(struct hv_vm *);
bool hv_console_open(struct hv_vm *);
void hv_console_close(struct hv_vm *);
int64_t hv_console_in(struct hv_vm *, const void *, unsigned);
int64_t hv_console_out(struct hv_vm *, void *, unsigned);
uint64_t hv_domain_owner(const struct hv_vm *);
struct hv_vm *hv_nat_guest_slot(unsigned vm_index);
void hv_nat_service_vm(struct hv_vm *, unsigned vm_index);
void hv_nat_release_vm(unsigned vm_index);
void hv_nat_activate_vm(unsigned vm_index, bool active);
unsigned hv_nat_stats_flows(void);
#endif
