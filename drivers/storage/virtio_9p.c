#include "virtio_9p.h"
#include "console.h"
#include "cpu.h"
#include "kfile.h"
#include "mmu.h"
#include "ninep.h"
#include "qemu_pci.h"
#include "user_abi.h"
#include "vfs.h"
#include <string.h>

enum { QUEUE = 8, VIRTIO_9P = 9, PCI_APERTURE = 65536 };
struct descriptor {
    uint64_t address;
    uint32_t bytes;
    uint16_t flags, next;
};
static struct descriptor descriptors[QUEUE] __attribute__((aligned(16)));
static volatile struct {
    uint16_t flags, index, ring[QUEUE];
} available __attribute__((aligned(2)));
static volatile struct {
    uint16_t flags, index;
    struct {
        uint32_t id, bytes;
    } ring[QUEUE];
} used __attribute__((aligned(4)));
static uint8_t tx[NINEP_MESSAGE] __attribute__((aligned(16)));
static uint8_t rx[NINEP_MESSAGE] __attribute__((aligned(16)));
static struct ninep client;
static uintptr_t base;
static struct qemu_pci pci;
static uintptr_t common, notification, isr;
static bool mounted;

static uint32_t rd(unsigned offset) { return *(volatile const uint32_t *)(base + offset); }
static void wr(unsigned offset, uint32_t value) { *(volatile uint32_t *)(base + offset) = value; }
static void address(unsigned offset, uintptr_t value)
{
    wr(offset, (uint32_t)value);
    wr(offset + 4, (uint32_t)(value >> 32));
}
static unsigned load8(uintptr_t address) { return *(volatile const uint8_t *)address; }
static unsigned load16(uintptr_t address) { return *(volatile const uint16_t *)address; }
static uint32_t load32(uintptr_t address) { return *(volatile const uint32_t *)address; }
static void store8(uintptr_t address, uint8_t value) { *(volatile uint8_t *)address = value; }
static void store16(uintptr_t address, uint16_t value) { *(volatile uint16_t *)address = value; }
static void store32(uintptr_t address, uint32_t value) { *(volatile uint32_t *)address = value; }
static void store_address(uintptr_t address, uintptr_t value)
{
    store32(address, (uint32_t)value);
    store32(address + 4, (uint32_t)(value >> 32));
}
static void broken(void)
{
    if (base) {
        wr(0x70, rd(0x70) | 128);
    } else {
        store8(common + 20, (uint8_t)(load8(common + 20) | 128));
    }
}

static bool exchange(void *context, const void *request, size_t bytes, void *response, size_t capacity, size_t *length)
{
    (void)context;
    if ((!base && !common) || bytes > sizeof(tx) || capacity > sizeof(rx)) { return false; }
    memcpy(tx, request, bytes);
    descriptors[0] = (struct descriptor){(uintptr_t)tx, (uint32_t)bytes, 1, 1};
    descriptors[1] = (struct descriptor){(uintptr_t)rx, (uint32_t)capacity, 2, 0};
    uint16_t before = used.index, index = available.index;
    available.ring[index % QUEUE] = 0;
    __asm__ volatile("dmb oshst" ::: "memory");
    available.index = (uint16_t)(index + 1);
    __asm__ volatile("dsb oshst" ::: "memory");
    if (base) {
        wr(0x50, 0);
    } else {
        store16(notification, 0);
    }
    uint64_t start = timer_ticks(), limit = timer_frequency() * 2;
    while (used.index == before) {
        if (timer_ticks() - start >= limit) {
            broken();
            return false;
        }
    }
    __asm__ volatile("dmb oshld" ::: "memory");
    unsigned slot = before % QUEUE;
    if (used.index != (uint16_t)(before + 1) || used.ring[slot].id != 0 || used.ring[slot].bytes > capacity) {
        broken();
        return false;
    }
    *length = used.ring[slot].bytes;
    memcpy(response, rx, *length);
    if (base) {
        uint32_t irq = rd(0x60);
        if (irq) { wr(0x64, irq); }
    } else {
        (void)load8(isr);
    }
    return true;
}

static bool matches_tag(uintptr_t config, unsigned bytes, const char *tag)
{
    unsigned count = load8(config) | load8(config + 1) << 8;
    if (!count || count > bytes - 2 || count > 254) { return false; }
    for (unsigned i = 0; i < count; ++i) {
        if ((unsigned char)tag[i] != load8(config + 2 + i) || !tag[i]) { return false; }
    }
    return !tag[count];
}

static bool setup_mmio(const char *tag)
{
    for (unsigned i = 0; i < 32; ++i) {
        uintptr_t candidate = 0x0a000000UL + i * 0x200;
        const volatile uint32_t *regs = (const volatile uint32_t *)candidate;
        if (regs[0] != 0x74726976 || regs[1] != 2 || regs[2] != VIRTIO_9P) { continue; }
        base = candidate;
        unsigned generation = rd(0xfc);
        if (matches_tag(base + 0x100, 256, tag) && rd(0xfc) == generation) { break; }
        base = 0;
    }
    if (!base) { return false; }
    wr(0x70, 0);
    if (rd(0x70)) { return false; }
    wr(0x70, 1);
    wr(0x70, 3);
    wr(0x14, 1);
    if (!(rd(0x10) & 1)) { return false; }
    wr(0x14, 0);
    if (!(rd(0x10) & 1)) { return false; }
    wr(0x24, 0);
    wr(0x20, 1);
    wr(0x24, 1);
    wr(0x20, 1);
    wr(0x70, 11);
    if (!(rd(0x70) & 8)) { return false; }
    wr(0x30, 0);
    if (rd(0x34) < QUEUE || rd(0x44)) { return false; }
    available.index = used.index = 0;
    available.flags = 1;
    wr(0x38, QUEUE);
    address(0x80, (uintptr_t)descriptors);
    address(0x90, (uintptr_t)&available);
    address(0xa0, (uintptr_t)&used);
    __asm__ volatile("dsb oshst" ::: "memory");
    wr(0x44, 1);
    wr(0x70, 15);
    return true;
}

struct pci_cap {
    uint32_t offset, length;
    unsigned bar;
};

static bool capabilities(uintptr_t config, struct pci_cap caps[5], uint32_t *multiplier)
{
    if (!(load16(config + 6) & 16)) { return false; }
    unsigned next = load8(config + 0x34);
    for (unsigned seen = 0; next && seen < 48; ++seen) {
        if (next < 0x40 || next > 0xfc || (next & 3)) { return false; }
        uintptr_t cap = config + next;
        unsigned id = load8(cap), length = load8(cap + 2);
        if (id == 9 && length >= 16 && length <= 256 - next) {
            unsigned type = load8(cap + 3);
            if (type >= 1 && type <= 4) {
                if (caps[type].length || (type == 2 && length < 20)) { return false; }
                caps[type] = (struct pci_cap){load32(cap + 8), load32(cap + 12), load8(cap + 4)};
                if (type == 2) { *multiplier = load32(cap + 16); }
            }
        }
        next = load8(cap + 1);
    }
    const unsigned minimum[] = {0, 56, 2, 1, 3};
    for (unsigned type = 1; type <= 4; ++type) {
        const struct pci_cap *cap = &caps[type];
        if (cap->bar != caps[1].bar || cap->offset >= PCI_APERTURE || cap->length < minimum[type] ||
            cap->length > PCI_APERTURE - cap->offset) {
            return false;
        }
    }
    return !next && !(caps[1].offset & 3) && !(caps[2].offset & 1);
}

static bool setup_pci(uintptr_t dtb, const char *tag)
{
    uintptr_t config;
    if (!qemu_pci_find_id(dtb, 0x10491af4, &config) && !qemu_pci_find_id(dtb, 0x10091af4, &config)) { return false; }
    struct pci_cap caps[5] = {0};
    uint32_t multiplier = 0;
    if (!capabilities(config, caps, &multiplier) ||
        !qemu_pci_open_bar(&pci, "virtio-9p", config, 0x10030000, PCI_APERTURE, caps[1].bar)) {
        return false;
    }
    for (unsigned type = 1; type <= 4; ++type) {
        if (caps[type].offset >= pci.bar_size || caps[type].length > pci.bar_size - caps[type].offset) {
            (void)qemu_pci_close(&pci);
            return false;
        }
    }
    uintptr_t cfg = pci.mmio + caps[4].offset;
    common = pci.mmio + caps[1].offset;
    unsigned generation = load8(common + 21);
    if (!matches_tag(cfg, caps[4].length, tag) || load8(common + 21) != generation) { goto fail; }
    store8(common + 20, 0);
    if (load8(common + 20)) { goto fail; }
    store8(common + 20, 1);
    store8(common + 20, 3);
    store32(common, 1);
    if (!(load32(common + 4) & 1)) { goto fail; }
    store32(common, 0);
    if (!(load32(common + 4) & 1)) { goto fail; }
    store32(common + 8, 0);
    store32(common + 12, 1);
    store32(common + 8, 1);
    store32(common + 12, 1);
    store8(common + 20, 11);
    if (!(load8(common + 20) & 8)) { goto fail; }
    store16(common + 22, 0);
    if (load16(common + 24) < QUEUE || load16(common + 28)) { goto fail; }
    uint64_t offset = (uint64_t)load16(common + 30) * multiplier;
    if ((offset & 1) || offset > caps[2].length - 2) { goto fail; }
    notification = pci.mmio + caps[2].offset + offset;
    isr = pci.mmio + caps[3].offset;
    available.index = used.index = 0;
    available.flags = 1;
    store16(common + 24, QUEUE);
    store_address(common + 32, (uintptr_t)descriptors);
    store_address(common + 40, (uintptr_t)&available);
    store_address(common + 48, (uintptr_t)&used);
    __asm__ volatile("dsb oshst" ::: "memory");
    store16(common + 28, 1);
    store8(common + 20, 15);
    return true;
fail:
    store8(common + 20, 0);
    common = 0;
    (void)qemu_pci_close(&pci);
    return false;
}

static enum fs_result lookup(const char *path, struct vfs_virtual_node *node)
{
    if (!path[9]) {
        *node = (struct vfs_virtual_node){.kind = VFS_DIRECTORY, .readonly = true};
        return FS_OK;
    }
    struct ninep_info info;
    enum fs_result r = ninep_stat(&client, path + 9, &info);
    if (r == FS_OK && info.bytes > UINT32_MAX) { return FS_FILE_TOO_LARGE; }
    if (r == FS_OK) {
        *node = (struct vfs_virtual_node){
            .kind = info.directory ? VFS_DIRECTORY : VFS_REMOTE_FILE, .bytes = info.bytes, .readonly = true};
    }
    return r;
}
static enum fs_result list(const char *path, ramfs_emit emit, void *context)
{ return ninep_list(&client, path + 9, emit, context); }
static enum fs_result open_node(const char *path, uint64_t owner, unsigned access)
{
    (void)path;
    (void)owner;
    return access == KFILE_READ ? FS_OK : FS_READ_ONLY;
}
static enum fs_result
read_node(const char *path, uint64_t owner, uint64_t offset, void *out, size_t bytes, size_t *count)
{
    (void)owner;
    if (offset > UINT32_MAX) { return FS_FILE_TOO_LARGE; }
    if (bytes > UINT32_MAX - offset) { bytes = (size_t)(UINT32_MAX - offset); }
    return ninep_read(&client, path + 9, offset, out, bytes, count);
}
static unsigned ready(const char *path, uint64_t owner, unsigned rights)
{
    (void)path;
    (void)owner;
    return client.failed ? UOS_EVENT_HANGUP : rights & KFILE_READ ? UOS_EVENT_READ : 0;
}

bool virtio_9p_command(const char *line, uintptr_t dtb)
{
    const char *command = "9pmount";
    while (*command && *line == *command) {
        ++line;
        ++command;
    }
    if (*command || (*line && *line != ' ')) { return false; }
    while (*line == ' ') { ++line; }
    if (!*line) {
        console_write("Usage: 9pmount TAG\n");
        return true;
    }
    if (mounted) {
        console_write("9P is already mounted at /mnt/host.\n");
        return true;
    }
    if (base || pci.ticket || !mmu_ensure_enabled() || (!setup_mmio(line) && (base || !setup_pci(dtb, line)))) {
        console_write("9P transport unavailable or mount tag does not match.\n");
        return true;
    }
    static const struct vfs_virtual_ops ops = {
        .lookup = lookup, .list = list, .open = open_node, .read = read_node, .ready = ready};
    client.exchange = exchange;
    enum fs_result r = ninep_attach(&client, "");
    if (r == FS_OK) { r = vfs_mount_host_share(&ops); }
    mounted = r == FS_OK;
    if (!mounted) { broken(); }
    console_write(mounted ? "9P mounted read-only at /mnt/host.\n" : "9P attach or mount failed.\n");
    if (mounted) { console_write(base ? "9P transport: modern MMIO.\n" : "9P transport: modern PCI.\n"); }
    return true;
}
