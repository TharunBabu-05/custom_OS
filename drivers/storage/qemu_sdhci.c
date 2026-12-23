#ifndef OUROS_PI5
#include "sdhci.h"
#include "console.h"
#include "cpu.h"
#include "crypto.h"
#include "mmu.h"
#include "qemu_pci.h"
#include "storage_cut.h"
#include <string.h>

static struct {
    struct qemu_pci pci;
    struct sdhci_host host;
    struct block_device device;
    bool open;
} qemu_sdhci;

static uint32_t sd_read32(void *context, unsigned offset)
{
    uint32_t v = *(volatile uint32_t *)((uintptr_t)context + offset);
    __asm__ volatile("dmb sy" ::: "memory");
    return v;
}

static void sd_write32(void *context, unsigned offset, uint32_t value)
{
    __asm__ volatile("dmb sy" ::: "memory");
    *(volatile uint32_t *)((uintptr_t)context + offset) = value;
    __asm__ volatile("dsb sy" ::: "memory");
}

static void sd_write8(void *context, unsigned offset, uint8_t value)
{
    __asm__ volatile("dmb sy" ::: "memory");
    *(volatile uint8_t *)((uintptr_t)context + offset) = value;
    __asm__ volatile("dsb sy" ::: "memory");
}

static uint64_t sd_ticks(void *context)
{
    (void)context;
    return timer_ticks();
}

static bool find_sdhci(uintptr_t dtb, uintptr_t *config)
{ return qemu_pci_find(dtb, 0x080501u, config) || qemu_pci_find(dtb, 0x080500u, config); }

static void run_sdhci_test(uintptr_t dtb, bool cut, enum storage_cut_case phase, bool roundtrip)
{
    uintptr_t config = 0;
    if (!mmu_enabled() || !timer_frequency() || qemu_sdhci.open || !find_sdhci(dtb, &config) ||
        !qemu_pci_open(&qemu_sdhci.pci, "qemu-sdhci", config, 0, 0x1000)) {
        console_write("QEMU sdhci-pci unavailable.\n");
        return;
    }
    const struct sdhci_io io = {sd_read32, sd_write32, sd_ticks, (void *)qemu_sdhci.pci.mmio, timer_frequency()};
    if (!sdhci_open(&qemu_sdhci.host, &io, sd_write8, NULL, true, &qemu_sdhci.device)) {
        (void)qemu_pci_close(&qemu_sdhci.pci);
        console_write("SDHCI open or card identification failed.\n");
        return;
    }
    qemu_sdhci.open = true;
    if (cut || roundtrip) {
        bool ok = roundtrip ? storage_spare_roundtrip(&qemu_sdhci.device, "sd")
                            : storage_cut_run(&qemu_sdhci.device, "sd", phase);
        bool closed = sdhci_close(&qemu_sdhci.host, sd_write8);
        bool released = qemu_pci_close(&qemu_sdhci.pci);
        if (!released || !closed) {
            console_write("FAIL: SD cut test detach unverified.\n");
        } else if (roundtrip && ok) {
            console_write("PASS: SD spare roundtrip and detach.\n");
        }
        qemu_sdhci.open = false;
        return;
    }
    uint64_t sectors = qemu_sdhci.device.sectors;
    console_write("SDHCI sectors=");
    console_u64(sectors);
    console_write(" rca=");
    console_hex(qemu_sdhci.host.rca);
    console_write("\n");

    unsigned char orig[512], test[512], obs[512];
    bool good = sectors >= 4 && qemu_sdhci.device.read(qemu_sdhci.device.context, sectors - 1, orig) == BLOCK_OK;
    for (unsigned i = 0; i < sizeof(test); ++i) { test[i] = (unsigned char)(i ^ 0x5au); }
    good = good && qemu_sdhci.device.write(qemu_sdhci.device.context, sectors - 1, test) == BLOCK_OK &&
        qemu_sdhci.device.flush(qemu_sdhci.device.context) == BLOCK_OK &&
        qemu_sdhci.device.read(qemu_sdhci.device.context, sectors - 1, obs) == BLOCK_OK &&
        crypto_equal(test, obs, sizeof(test));
    /* Verify out-of-range gating, simulated error recovery, and clean restore. */
    good = good && qemu_sdhci.device.read(qemu_sdhci.device.context, sectors, obs) == BLOCK_RANGE &&
        sdhci_recover(&qemu_sdhci.host) == BLOCK_OK &&
        qemu_sdhci.device.write(qemu_sdhci.device.context, sectors - 1, orig) == BLOCK_OK &&
        qemu_sdhci.device.flush(qemu_sdhci.device.context) == BLOCK_OK &&
        qemu_sdhci.device.read(qemu_sdhci.device.context, sectors - 1, obs) == BLOCK_OK &&
        crypto_equal(orig, obs, sizeof(orig));

    bool closed = sdhci_close(&qemu_sdhci.host, sd_write8);
    bool released = qemu_pci_close(&qemu_sdhci.pci);
    qemu_sdhci.open = false;
    console_write(
        good && closed && released ? "PASS: QEMU sdhci-pci read, write, flush, recovery and detach restored.\n"
                                   : "FAIL: QEMU sdhci-pci test failed.\n");
}

static bool same(const char *a, const char *b)
{
    while (*a && *a == *b) {
        ++a;
        ++b;
    }
    return *a == *b;
}

bool qemu_sdhci_command(const char *line, uintptr_t dtb)
{
    enum storage_cut_case phase = STORAGE_CUT_COMMITTED;
    if (same(line, "sdcut recover")) {
        phase = STORAGE_CUT_RECOVER_NEW;
    } else if (same(line, "sdcut recover-old")) {
        phase = STORAGE_CUT_RECOVER_OLD;
    } else if (same(line, "sdcut before")) {
        phase = STORAGE_CUT_BEFORE;
    } else if (same(line, "sdcut replay-cut")) {
        phase = STORAGE_CUT_REPLAY;
    }
    if (phase != STORAGE_CUT_COMMITTED || same(line, "sdcut")) {
        run_sdhci_test(dtb, true, phase, false);
        return true;
    }
    if (same(line, "sdhcitest")) {
        run_sdhci_test(dtb, false, STORAGE_CUT_COMMITTED, false);
        return true;
    }
    if (same(line, "sdroundtrip")) {
        run_sdhci_test(dtb, false, STORAGE_CUT_COMMITTED, true);
        return true;
    }
    if (same(line, "sdhciinfo")) {
        uintptr_t config = 0;
        if (!find_sdhci(dtb, &config)) {
            console_write("No QEMU sdhci-pci endpoint.\n");
            return true;
        }
        console_write("QEMU sdhci-pci config=");
        console_hex(config);
        console_write(qemu_sdhci.open ? " state=attached\n" : " state=idle\n");
        return true;
    }
    return false;
}
#endif
