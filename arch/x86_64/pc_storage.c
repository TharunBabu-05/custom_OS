#include "pc_storage.h"
#include "nvme.h"
#include "x86_platform.h"
#include <string.h>

enum {
    AHCI_CMD = 0x18,
    AHCI_CI = 0x38,
    AHCI_IS = 0x10,
    AHCI_SERR = 0x30,
    AHCI_TFD = 0x20,
    AHCI_SSTS = 0x28,
    AHCI_ST = 1,
    AHCI_FRE = 16,
    AHCI_FR = 1 << 14,
    AHCI_CR = 1 << 15
};
static struct {
    volatile uint32_t *port;
    uint64_t (*clock_us)(void);
    uint64_t sectors;
    bool ready;
} sata;
static _Alignas(1024) uint32_t command_list[256];
static _Alignas(256) unsigned char received_fis[256];
static _Alignas(128) unsigned char command_table[144];
static _Alignas(512) unsigned char transfer[512];
static _Alignas(4096) unsigned char nvme_memory[NVME_DMA_PAGES * 4096];
static _Alignas(4096) uint64_t storage_directory[512];
static _Alignas(4096) uint64_t storage_table[512];
static struct nvme_controller nvme;
static void diagnostic(const char *message, uint32_t value)
{
    static const char hex[] = "0123456789abcdef";
    char digits[10];
    for (unsigned i = 0; i < 8; ++i) { digits[7 - i] = hex[(value >> (i * 4)) & 15]; }
    digits[8] = '\n';
    digits[9] = 0;
    x86_console_print(message);
    x86_console_print(digits);
}

static uint32_t pci_read(uint32_t bdf, unsigned reg)
{
    uint32_t address = bdf | reg, value;
    __asm__ volatile("outl %0,%1" ::"a"(address), "Nd"((uint16_t)0xcf8) : "memory");
    __asm__ volatile("inl %1,%0" : "=a"(value) : "Nd"((uint16_t)0xcfc));
    return value;
}

static void pci_command(uint32_t bdf, uint16_t flags)
{
    __asm__ volatile("outl %0,%1" ::"a"(bdf | 4u), "Nd"((uint16_t)0xcf8) : "memory");
    __asm__ volatile("outw %0,%1" ::"a"(flags), "Nd"((uint16_t)0xcfc) : "memory");
}

static bool wait(volatile const uint32_t *reg, uint32_t mask, uint32_t want, uint64_t budget)
{
    uint64_t start = sata.clock_us();
    for (unsigned i = 0; i < 16000000; ++i) {
        uint32_t value = *reg;
        if (value == UINT32_MAX) { return false; }
        if ((value & mask) == want) { return true; }
        if (sata.clock_us() - start >= budget) { break; }
        __asm__ volatile("pause");
    }
    return false;
}

static bool stop_port(void)
{
    volatile uint32_t *port = sata.port;
    sata.ready = false;
    port[AHCI_CMD / 4] &= ~AHCI_ST;
    if (!wait(port + AHCI_CMD / 4, AHCI_CR, 0, 500000)) { return false; }
    port[AHCI_CMD / 4] &= ~AHCI_FRE;
    return wait(port + AHCI_CMD / 4, AHCI_FR, 0, 500000);
}

static enum block_result sata_media(void *context)
{
    (void)context;
    return sata.ready && (sata.port[AHCI_SSTS / 4] & 0xf0f) == 0x103 ? BLOCK_OK : BLOCK_NOT_READY;
}

static enum block_result issue(unsigned op, uint64_t lba, bool write, void *data)
{
    volatile uint32_t *port = sata.port;
    if (sata_media(NULL) != BLOCK_OK) { return BLOCK_NOT_READY; }
    if (!wait(port + AHCI_TFD / 4, 0x88, 0, 500000) || port[AHCI_CI / 4]) {
        (void)stop_port();
        return BLOCK_TIMEOUT;
    }
    memset(command_table, 0, sizeof(command_table));
    command_table[0] = 0x27;
    command_table[1] = 0x80;
    command_table[2] = (unsigned char)op;
    if (op == 0x25 || op == 0x35) {
        for (unsigned i = 0; i < 6; ++i) { command_table[(i < 3 ? 4 : 5) + i] = (unsigned char)(lba >> (8 * i)); }
        command_table[7] = 0x40;
        command_table[12] = 1;
    }
    uint32_t *desc = (void *)(command_table + 128);
    if (data) {
        desc[0] = (uint32_t)(uintptr_t)transfer;
        desc[1] = (uint32_t)((uintptr_t)transfer >> 32);
        desc[3] = 511;
        if (write) { memcpy(transfer, data, sizeof(transfer)); }
    }
    command_list[0] = 5u | (write ? 1u << 6 : 0) | (data ? 1u << 16 : 0);
    command_list[1] = 0;
    command_list[2] = (uint32_t)(uintptr_t)command_table;
    command_list[3] = (uint32_t)((uintptr_t)command_table >> 32);
    port[AHCI_IS / 4] = UINT32_MAX;
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    port[AHCI_CI / 4] = 1;
    if (!wait(port + AHCI_CI / 4, 1, 0, 2000000)) {
        (void)stop_port();
        return BLOCK_TIMEOUT;
    }
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    if ((port[AHCI_IS / 4] & 0x7d000000) || (port[AHCI_TFD / 4] & 1) ||
        (data && *(volatile uint32_t *)(command_list + 1) != 512)) {
        return BLOCK_IO;
    }
    if (data && !write) { memcpy(data, transfer, sizeof(transfer)); }
    return BLOCK_OK;
}

static enum block_result read_sata(void *context, uint64_t lba, unsigned char *out)
{
    (void)context;
    return lba < sata.sectors ? issue(0x25, lba, false, out) : BLOCK_RANGE;
}
static enum block_result write_sata(void *context, uint64_t lba, const unsigned char *in)
{
    (void)context;
    return lba < sata.sectors ? issue(0x35, lba, true, (void *)in) : BLOCK_RANGE;
}
static enum block_result flush_sata(void *context)
{
    (void)context;
    return issue(0xea, 0, false, NULL);
}

static uint16_t word(const unsigned char *p) { return p[0] | (uint16_t)p[1] << 8; }

static bool ahci_start(uintptr_t base, unsigned index, struct block_device *out)
{
    volatile uint32_t *hba = (void *)base;
    if (index >= 32 || !(hba[3] & (1u << index))) {
        diagnostic("AHCI implemented ports=", hba[3]);
        return false;
    }
    if (hba[9] & 1) {
        hba[10] |= 2;
        if (!wait(hba + 10, 0x11, 0, 2000000)) { return false; }
    }
    hba[1] = (hba[1] | (1u << 31)) & ~2u;
    volatile uint32_t *port = hba + 0x40 + index * 0x20;
    if ((port[AHCI_SSTS / 4] & 0xf0f) != 0x103 || port[0x24 / 4] != 0x00000101) {
        diagnostic("AHCI SATA status=", port[AHCI_SSTS / 4]);
        diagnostic("AHCI SATA signature=", port[0x24 / 4]);
        return false;
    }
    sata.port = port;
    if (!stop_port() || port[AHCI_CI / 4] || port[0x34 / 4]) { return false; }
    memset(command_list, 0, sizeof(command_list));
    memset(received_fis, 0, sizeof(received_fis));
    port[0] = (uint32_t)(uintptr_t)command_list;
    port[1] = (uint32_t)((uintptr_t)command_list >> 32);
    port[2] = (uint32_t)(uintptr_t)received_fis;
    port[3] = (uint32_t)((uintptr_t)received_fis >> 32);
    port[0x14 / 4] = 0;
    port[AHCI_IS / 4] = UINT32_MAX;
    port[AHCI_SERR / 4] = UINT32_MAX;
    port[AHCI_CMD / 4] |= AHCI_FRE;
    port[AHCI_CMD / 4] |= AHCI_ST;
    sata.ready = true;
    unsigned char identify[512];
    enum block_result identified = issue(0xec, 0, false, identify);
    if (identified != BLOCK_OK || (word(identify + 166) & 0xc400) != 0x4400 ||
        ((word(identify + 212) & 0xd000) == 0x5000 && (word(identify + 234) != 256 || word(identify + 236)))) {
        diagnostic("AHCI IDENTIFY result=", identified);
        if (identified == BLOCK_OK) { diagnostic("AHCI SATA capabilities=", word(identify + 166)); }
        (void)stop_port();
        return false;
    }
    memcpy(&sata.sectors, identify + 200, 8);
    if (!sata.sectors || sata.sectors > (UINT64_C(1) << 48)) {
        (void)stop_port();
        return false;
    }
    bool writable = (word(identify + 166) & (1u << 13)) != 0;
    *out = (struct block_device){
        .name = "ahci",
        .sectors = sata.sectors,
        .capacity_known = true,
        .read = read_sata,
        .write = writable ? write_sata : NULL,
        .flush = writable ? flush_sata : NULL,
        .check_media = sata_media};
    return true;
}

static uint32_t nv_read(void *context, unsigned reg) { return *(volatile uint32_t *)((uintptr_t)context + reg); }
static void nv_write(void *context, unsigned reg, uint32_t value)
{
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    *(volatile uint32_t *)((uintptr_t)context + reg) = value;
}
static uint64_t nv_clock(void *context)
{
    (void)context;
    return sata.clock_us();
}

static uintptr_t map_mmio(const struct x86_efi_handoff *boot, uint64_t base, unsigned aperture)
{
    const uint64_t span = UINT64_C(0x200000);
    uint32_t width = 0x80000008, unused_b, unused_c, unused_d;
    __asm__ volatile("cpuid" : "+a"(width), "=b"(unused_b), "=c"(unused_c), "=d"(unused_d));
    width &= 255;
    if (width < 32 || width > 52 || base < 0x10000000 || base + aperture < base ||
        base + aperture > (UINT64_C(1) << width) || (base & 0xfff)) {
        return 0;
    }
    uint64_t begin = base < UINT64_C(0x100000000) ? base & ~(span - 1) : base;
    uint64_t limit = base < UINT64_C(0x100000000) ? (base + aperture + span - 1) & ~(span - 1) : base + aperture;
    for (uint64_t at = 0; at < boot->map_bytes; at += boot->descriptor_bytes) {
        struct efi_descriptor row;
        memcpy(&row, (const void *)(uintptr_t)(boot->map + at), sizeof(row));
        uint64_t end = row.physical + row.pages * 4096;
        if (row.physical < limit && begin < end && row.type != 0 && row.type != 11 && row.type != 12) { return 0; }
    }
    extern uint64_t x86_pd[];
    for (uint64_t page = begin; page < limit && page < UINT64_C(0x100000000); page += span) {
        x86_pd[page / span] |= (1u << 4);
    }
    for (unsigned page = 0; page < aperture / 4096; ++page) {
        storage_table[page] = (base + page * 4096) | UINT64_C(0x800000000000001b);
    }
    storage_directory[0] = (uintptr_t)storage_table | 3;
    x86_pdpt[X86_STORAGE_PDPT_SLOT] = (uintptr_t)storage_directory | 3;
    uint64_t root;
    __asm__ volatile("mov %%cr3,%0; mov %0,%%cr3" : "=&r"(root)::"memory");
    return (uintptr_t)X86_STORAGE_PDPT_SLOT << 30;
}

bool x86_pc_storage_attach(
    const struct x86_efi_handoff *boot, uint64_t (*clock_us)(void), struct block_device *out, bool *required)
{
    /* Match the PCI function and SATA port or NVMe namespace from EFI's path. */
    uint32_t bdf = 0, kind = 0, target = 0;
    for (unsigned at = 0; at + 4 <= boot->device_path_bytes;) {
        const unsigned char *node = boot->device_path + at;
        unsigned size = word(node + 2);
        if (size < 4 || size > boot->device_path_bytes - at) { return false; }
        if (node[0] == 1 && node[1] == 1 && size == 6) {
            if (bdf || node[4] > 7 || node[5] > 31) { return false; }
            bdf = 0x80000000u | (unsigned)node[5] << 11 | (unsigned)node[4] << 8;
        }
        if (node[0] == 3 && node[1] == 18 && size == 10) {
            *required = true;
            if (kind) { return false; }
            kind = 0x010601;
            target = word(node + 4);
        } else if (node[0] == 3 && node[1] == 23 && size == 16) {
            *required = true;
            if (kind) { return false; }
            kind = 0x010802;
            memcpy(&target, node + 4, 4);
            if (!target || target == UINT32_MAX) { return false; }
        }
        at += size;
    }
    if (!bdf || !kind) { return false; }
    if ((pci_read(bdf, 8) >> 8) != kind) {
        diagnostic("EFI storage PCI class mismatch=", pci_read(bdf, 8) >> 8);
        return false;
    }
    bool is_nvme = kind == 0x010802;
    uint32_t bar = pci_read(bdf, is_nvme ? 0x10 : 0x24);
    uint64_t physical = bar & ~15u;
    if (bar & 7) {
        if (!is_nvme || (bar & 7) != 4) {
            diagnostic("EFI storage BAR type or address unsupported=", bar);
            return false;
        }
        physical |= (uint64_t)pci_read(bdf, 0x14) << 32;
    }
    unsigned aperture = is_nvme ? 0x4000 : 0x2000;
    uintptr_t base = map_mmio(boot, physical, aperture);
    if (!base) {
        diagnostic("EFI storage BAR outside supported MMIO window=", bar);
        return false;
    }
    uint16_t previous = (uint16_t)pci_read(bdf, 4);
    pci_command(bdf, previous | 0x406);
    sata.clock_us = clock_us;
    if (is_nvme) {
        const struct nvme_io_ops ops = {
            .context = (void *)base,
            .read32 = nv_read,
            .write32 = nv_write,
            .ticks = nv_clock,
            .hz = 1000000,
            .dma_base = (uintptr_t)nvme_memory,
            .phys_base = nvme_memory};
        /* Firmware may leave its admin queue enabled after ExitBootServices. */
        nv_write((void *)base, 0x0c, UINT32_MAX);
        nv_write((void *)base, 0x14, 0);
        if (wait((volatile uint32_t *)(base + 0x1c), 1, 0, 5000000) && nvme_core_init_namespace(&nvme, &ops, target)) {
            nvme_core_block_device(&nvme, "nvme", true, out);
            return true;
        }
        diagnostic("EFI NVMe controller status=", nv_read((void *)base, 0x1c));
    } else if (ahci_start(base, target, out)) {
        return true;
    }
    /* Static DMA allocations remain reserved even if the controller could not stop. */
    pci_command(bdf, previous & ~4u);
    return false;
}
