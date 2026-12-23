/* QEMU fw_cfg DMA handoff. Scanout is reserved before PMM initialization. */
#include "framebuffer.h"
#include "dt_property.h"
#include "cpu.h"
#include "crypto.h"
#include <string.h>

enum { FW_CFG_FILE_DIR = 0x19, FW_CFG_DMA_WRITE = 16, FW_CFG_DMA_SELECT = 8, RAMFB_BYTES = 28 };
static struct {
    volatile uint32_t control;
    uint32_t length;
    uint64_t address;
    unsigned char config[RAMFB_BYTES];
} transfer __attribute__((aligned(64)));

static uint32_t be32(const unsigned char *p)
{ return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }

static void select_item(uintptr_t base, unsigned item)
{ *(volatile uint16_t *)(base + 8) = __builtin_bswap16((uint16_t)item); }

static void read_item(uintptr_t base, void *out, size_t bytes)
{
    unsigned char *p = out;
    while (bytes--) { *p++ = *(volatile uint8_t *)base; }
}

static unsigned ramfb_item(uintptr_t base)
{
    unsigned char header[4], entry[64];
    select_item(base, 0);
    read_item(base, header, sizeof(header));
    if (!crypto_equal(header, "QEMU", 4)) { return 0; }
    select_item(base, 1);
    read_item(base, header, sizeof(header));
    if (!(header[0] & 2)) { return 0; }
    select_item(base, FW_CFG_FILE_DIR);
    read_item(base, header, sizeof(header));
    unsigned count = be32(header);
    if (count > 512) { return 0; }
    for (unsigned i = 0; i < count; ++i) {
        read_item(base, entry, sizeof(entry));
        if (crypto_equal(entry + 8, "etc/ramfb", sizeof("etc/ramfb")) && be32(entry) == RAMFB_BYTES) {
            unsigned item = (unsigned)entry[4] << 8 | entry[5];
            return item >= 0x20 && item < 0x4000 ? item : 0;
        }
    }
    return 0;
}

static bool publish(uintptr_t base, unsigned item, const struct fb_mode *mode)
{
    uint64_t address = __builtin_bswap64(mode->base);
    uint32_t words[] = {
        __builtin_bswap32(0x34325258), 0, __builtin_bswap32(mode->width), __builtin_bswap32(mode->height),
        __builtin_bswap32(mode->stride)};
    memcpy(transfer.config, &address, sizeof(address));
    memcpy(transfer.config + 8, words, sizeof(words));
    transfer.control = __builtin_bswap32(item << 16 | FW_CFG_DMA_SELECT | FW_CFG_DMA_WRITE);
    transfer.length = __builtin_bswap32(RAMFB_BYTES);
    transfer.address = __builtin_bswap64((uintptr_t)transfer.config);
    __asm__ volatile("dsb sy" ::: "memory");
    *(volatile uint64_t *)(base + 16) = __builtin_bswap64((uintptr_t)&transfer);
    uint64_t start = timer_ticks(), limit = timer_frequency() / 4;
    do {
        uint32_t control = __builtin_bswap32(transfer.control);
        if (!control || (control & 1)) { return !control; }
    } while (timer_ticks() - start < limit);
    return false;
}

bool qemu_ramfb_init(const void *dtb, size_t bytes, struct memory_map *map, struct fb_mode *out)
{
    const unsigned char *p;
    uint32_t length;
    if (!dt_property(dtb, bytes, "/fw-cfg@9020000", "reg", &p, &length) || length != 16 || be32(p) ||
        be32(p + 4) != 0x09020000 || be32(p + 8) || be32(p + 12) < 24) {
        return false;
    }
    const uintptr_t base = 0x09020000;
    unsigned item = ramfb_item(base);
    if (!item) { return false; }
    struct fb_mode mode = {.width = 1280, .height = 800, .format = FB_XRGB8888};
    if (dt_property(dtb, bytes, "/chosen", "bootargs", &p, &length)) {
        for (unsigned start = 0; start < length;) {
            unsigned end = start;
            while (end < length && p[end] && p[end] != ' ' && p[end] != '\t') { ++end; }
            static const char small[] = "ouros.ramfb=800x600", large[] = "ouros.ramfb=1920x1080";
            if (end - start == sizeof(small) - 1 && crypto_equal(p + start, small, sizeof(small) - 1)) {
                mode.width = 800;
                mode.height = 600;
            } else if (end - start == sizeof(large) - 1 && crypto_equal(p + start, large, sizeof(large) - 1)) {
                mode.width = 1920;
                mode.height = 1080;
            }
            start = end + 1;
        }
    }
    mode.stride = mode.width * 4;
    mode.size = (uint64_t)mode.stride * mode.height;
    for (unsigned bank = 0; bank < map->ram_count; ++bank) {
        struct memory_range range = map->ram[bank];
        uint64_t top = (range.base + range.size) & ~(PAGE_SIZE - 1);
        const uint64_t block = 1ULL << 21;
        uint64_t end = top & ~(block - 1), span = (mode.size + block - 1) & ~(block - 1);
        if (end >= range.base && end - range.base >= span) {
            struct fb_mode reserved = mode;
            reserved.base = end - span;
            reserved.size = span;
            struct memory_map candidate = *map;
            if (fb_claim(&reserved, &candidate, false)) {
                mode.base = reserved.base;
                memset((void *)(uintptr_t)mode.base, 0, (size_t)span);
                if (!publish(base, item, &mode)) { return false; }
                *map = candidate;
                *out = mode;
                return true;
            }
        }
        for (unsigned attempt = 0; attempt < 32 && top > range.base && top - range.base >= mode.size; ++attempt) {
            mode.base = top - mode.size;
            struct memory_map candidate = *map;
            if (fb_claim(&mode, &candidate, false)) {
                memset((void *)(uintptr_t)mode.base, 0, (size_t)mode.size);
                if (!publish(base, item, &mode)) { return false; }
                *map = candidate;
                *out = mode;
                return true;
            }
            top = mode.base;
        }
    }
    return false;
}
