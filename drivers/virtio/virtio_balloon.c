#include "virtio_balloon.h"
#include "virtio_mmio.h"
#include "cpu.h"
#include "console.h"
#include "memory.h"
#include "mmu.h"
#include <string.h>

enum { BALLOON_DEVICE = 5, MUST_TELL_HOST = 1, MAX_PAGES = 8192, GENERAL_RESERVE = 4096, BATCH = 64 };
static struct virtio_mmio device;
static uint32_t pages[MAX_PAGES];
static unsigned actual, target, pending;
static uint16_t consumed[2];
static uint64_t deadline, returns, inflated, deflated;
static bool failed, deflating;

bool balloon_poll_needed(void) { return device.base && !failed; }
void balloon_service(void)
{
    if (!balloon_poll_needed()) { return; }
    uintptr_t base = device.base;
    if (pending) {
        unsigned which = deflating ? 1 : 0, length;
        int id = virtio_queue_pop(&device.queues[which], &consumed[which], &length);
        if (id == -1 && timer_ticks() < deadline) { return; }
        if (id != 0 || length) {
            failed = true;
            return;
        }
        if (deflating) {
            while (pending) {
                uint64_t address = (uint64_t)pages[actual - 1] * PAGE_SIZE;
                if (!page_free(address)) {
                    failed = true;
                    return;
                }
                --actual;
                --pending;
                ++deflated;
            }
        } else {
            actual += pending;
            inflated += pending;
            pending = 0;
        }
        ++returns;
        virtio_mmio_write(base, VMMIO_CONFIG + 4, actual);
        virtio_mmio_ack(base);
    }
    target = virtio_mmio_read(base, VMMIO_CONFIG);
    if (target > MAX_PAGES) { target = MAX_PAGES; }
    if (actual == target) { return; }
    deflating = actual > target;
    unsigned n = deflating ? actual - target : target - actual;
    if (n > BATCH) { n = BATCH; }
    unsigned port = deflating ? 1 : 0;
    if (deflating) {
        pending = n;
        memcpy(device.queues[port].buffers[0], pages + actual - pending, pending * sizeof(*pages));
    } else {
        struct page_stats stats = pages_stats();
        if (stats.free_pages <= GENERAL_RESERVE) { return; }
        if (n > stats.free_pages - GENERAL_RESERVE) { n = (unsigned)(stats.free_pages - GENERAL_RESERVE); }
        while (pending < n) {
            uint64_t pa;
            if (!page_alloc(&pa)) { break; }
            pages[actual + pending++] = (uint32_t)(pa / PAGE_SIZE);
        }
        if (!pending) { return; }
        memcpy(device.queues[port].buffers[0], pages + actual, pending * sizeof(*pages));
    }
    virtio_mmio_submit(&device, port, 0, pending * sizeof(*pages), false);
    virtio_mmio_write(base, VMMIO_NOTIFY, port);
    deadline = timer_ticks() + timer_frequency();
}
static bool same(const char *a, const char *b)
{
    while (*a && *a == *b) {
        ++a;
        ++b;
    }
    return *a == *b;
}
bool balloon_command(const char *line)
{
    static const char name[] = "balloon";
    unsigned i = 0;
    while (name[i] && line[i] == name[i]) { ++i; }
    if (name[i] || (line[i] && line[i] != ' ')) { return false; }
    const char *action = line + i;
    if (same(action, " on")) {
        if (device.base) {
            console_write("Balloon already attached.\n");
            return true;
        }
        if (!mmu_ensure_enabled() ||
            !virtio_mmio_attach(&device, BALLOON_DEVICE, 2, 0, MUST_TELL_HOST, "virtio-balloon")) {
            console_write("VirtIO balloon unavailable.\n");
            return true;
        }
        virtio_mmio_write(device.base, VMMIO_CONFIG + 4, 0);
        console_write("VirtIO balloon attached.\n");
        return true;
    }
    if (*action && !same(action, " info")) {
        console_write("balloon on|info\n");
        return true;
    }
    console_write("Balloon state=");
    console_write(failed ? "failed" : device.base ? "active" : "off");
    console_write(" target_pages=");
    console_u64(target);
    console_write(" actual_pages=");
    console_u64(actual);
    console_write(" pending_pages=");
    console_u64(pending);
    console_write(" completed_batches=");
    console_u64(returns);
    console_write(" inflated=");
    console_u64(inflated);
    console_write(" deflated=");
    console_u64(deflated);
    console_write("\n");
    return true;
}
