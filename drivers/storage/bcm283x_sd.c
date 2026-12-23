/* BCM283x Arasan EMMC/SDHCI storage driver for Raspberry Pi Zero 2 W / QEMU raspi3b. */
#include "sdhci.h"
#include "block.h"
#include "console.h"
#include "cpu.h"
#include "mmu.h"
#include "resources.h"
#include "wifi.h"
#include "xhci_test.h"

enum { BCM283X_EMMC_BASE = 0x3f300000ULL, BCM283X_EMMC_SPAN = 0x1000U };

static struct {
    struct sdhci_host host;
    unsigned ticket;
    bool open;
} emmc;

static uint32_t sd_read32(void *context, unsigned offset)
{
    (void)context;
    uint32_t v = *(volatile uint32_t *)(uintptr_t)(BCM283X_EMMC_BASE + offset);
    __asm__ volatile("dmb sy" ::: "memory");
    return v;
}

static void sd_write32(void *context, unsigned offset, uint32_t value)
{
    (void)context;
    __asm__ volatile("dmb sy" ::: "memory");
    *(volatile uint32_t *)(uintptr_t)(BCM283X_EMMC_BASE + offset) = value;
    __asm__ volatile("dsb sy" ::: "memory");
}

static void sd_write8(void *context, unsigned offset, uint8_t value)
{
    (void)context;
    __asm__ volatile("dmb sy" ::: "memory");
    /* BCM283x Arasan EMMC requires aligned 32-bit MMIO writes on QEMU raspi3b & HW. */
    unsigned aligned = offset & ~3u;
    unsigned shift = (offset & 3u) * 8u;
    uint32_t word = *(volatile uint32_t *)(uintptr_t)(BCM283X_EMMC_BASE + aligned);
    word = (word & ~(0xffu << shift)) | ((uint32_t)value << shift);
    *(volatile uint32_t *)(uintptr_t)(BCM283X_EMMC_BASE + aligned) = word;
    __asm__ volatile("dsb sy" ::: "memory");
}

static uint64_t sd_ticks(void *context)
{
    (void)context;
    return timer_ticks();
}

bool platform_storage_attach(struct block_device *device, uintptr_t dtb)
{
    (void)dtb;
    if (!device || emmc.open || !mmu_dma_compatible() || !timer_frequency()) { return false; }
    const struct resource_range claim = {RESOURCE_MMIO, 0, BCM283X_EMMC_BASE, BCM283X_EMMC_SPAN};
    emmc.ticket = resource_acquire("bcm283x-sdhci", &claim, 1u);
    if (!emmc.ticket) { return false; }

    const struct sdhci_io io = {sd_read32, sd_write32, sd_ticks, NULL, timer_frequency()};
    if (!sdhci_open(&emmc.host, &io, sd_write8, NULL, true, device)) {
        (void)sdhci_close(&emmc.host, sd_write8);
        (void)resource_release(emmc.ticket);
        emmc.ticket = 0;
        return false;
    }
    emmc.open = true;
    return true;
}

enum block_result platform_storage_quiesce(void)
{
    if (!emmc.open) { return BLOCK_OK; }
    bool closed = sdhci_close(&emmc.host, sd_write8);
    bool freed = !emmc.ticket || resource_release(emmc.ticket);
    if (closed && freed) {
        emmc.open = false;
        emmc.ticket = 0;
        return BLOCK_OK;
    }
    return BLOCK_IO;
}

void platform_storage_info(void)
{
    const struct sdhci_io io = {.read = sd_read32};
    struct sdhci_card_state card = sdhci_card_status(&io);
    console_write("Storage backend: BCM283x Arasan SDHCI (EMMC at ");
    console_hex(BCM283X_EMMC_BASE);
    console_write(")\npresent=");
    console_write(card.present ? "yes" : "no");
    console_write(" stable=");
    console_write(card.stable ? "yes" : "no");
    console_write(" powered=");
    console_write(card.powered ? "yes" : "no");
    console_write(" clocked=");
    console_write(card.clocked ? "yes" : "no");
    console_write(" state=");
    console_write(emmc.open ? "attached" : block_error(emmc.host.error));
    console_write("\n");
}

void platform_wifi_probe(void) { console_write("No Pi 5 SDIO Wi-Fi host on BCM283x.\n"); }
void platform_wifi_init(uintptr_t dtb)
{
    (void)dtb;
    console_write("No Pi 5 SDIO Wi-Fi host on BCM283x.\n");
}
void platform_wifi_status(void) { console_write("No Pi 5 SDIO Wi-Fi host on BCM283x.\n"); }
void platform_wifi_cores(void) { console_write("No Pi 5 SDIO Wi-Fi cores on BCM283x.\n"); }
void platform_wifi_load(void) { console_write("No Pi 5 Wi-Fi firmware target on BCM283x.\n"); }
void platform_wifi_start(void) { console_write("No Pi 5 Wi-Fi firmware CPU on BCM283x.\n"); }
void platform_wifi_control(void) { console_write("No Pi 5 Wi-Fi control channel on BCM283x.\n"); }
void platform_wifi_caps(void) { console_write("No Pi 5 Wi-Fi capabilities on BCM283x.\n"); }
void platform_wifi_prepare(const char *c)
{
    (void)c;
    console_write("No Pi 5 Wi-Fi radio on BCM283x.\n");
}
void platform_wifi_scan(void) { console_write("No Pi 5 Wi-Fi radio on BCM283x.\n"); }
void platform_wifi_target(const char *s)
{
    (void)s;
    console_write("No Pi 5 Wi-Fi radio on BCM283x.\n");
}
void platform_wifi_auth_prepare(const char *s)
{
    (void)s;
    console_write("No Pi 5 Wi-Fi radio on BCM283x.\n");
}
void platform_wifi_join_probe(const char *s)
{
    (void)s;
    console_write("No Pi 5 Wi-Fi radio on BCM283x.\n");
}
void platform_wifi_sae_probe(const char *s)
{
    (void)s;
    console_write("No Pi 5 Wi-Fi radio on BCM283x. No password requested.\n");
}
void platform_wifi_sae_auth(const char *s)
{
    (void)s;
    console_write("No Pi 5 Wi-Fi radio on BCM283x. No password requested.\n");
}
void platform_wifi_assoc(const char *s)
{
    (void)s;
    console_write("No Pi 5 Wi-Fi radio on BCM283x. No password requested.\n");
}
void platform_wifi_dhcp(const char *s)
{
    (void)s;
    console_write("No Pi 5 Wi-Fi radio on BCM283x. No password requested.\n");
}
void platform_wifi_ping(const char *s)
{
    (void)s;
    console_write("No Pi 5 Wi-Fi radio on BCM283x. No password requested.\n");
}
void platform_wifi_connect(const char *s)
{
    (void)s;
    console_write("No Pi 5 Wi-Fi radio on BCM283x. No password requested.\n");
}
void platform_wifi_background(const char *s)
{
    (void)s;
    console_write("No Pi 5 Wi-Fi radio on BCM283x. No password requested.\n");
}
void platform_network_ping(const char *t)
{
    (void)t;
    console_write("No background Wi-Fi session on BCM283x.\n");
}
void platform_network_renew(void) { console_write("No background Wi-Fi session on BCM283x.\n"); }
void platform_network_info(void) { console_write("No live Wi-Fi DHCP lease on BCM283x.\n"); }
void platform_usb_test(uintptr_t dtb, uintptr_t uart)
{
    (void)dtb;
    (void)uart;
    console_write("xHCI host DMA test unavailable on BCM283x.\n");
}
void platform_usb_enumerate(uintptr_t dtb, uintptr_t uart)
{
    (void)dtb;
    (void)uart;
    console_write("xHCI enumeration unavailable on BCM283x.\n");
}
