#include "rp1_msix.h"
#include "exception.h"
#include "rp1_probe.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

static uint32_t registers[0x9310 / 4];
static unsigned writes, config_reads;
static bool fail_restore, fail_select;
static unsigned window_writes, failed_write, failed_read, failed_readback_write;
static bool failure_lands, drop_link;
enum {
    BUSES = 0x18 / 4,
    INDEX = 0x9000 / 4,
    ENDPOINT = 0x8000 / 4,
    LINK = 0x4068 / 4,
    BAR4 = 0x40d4 / 4,
    REMAP4 = 0x410c / 4
};
static unsigned bus_writes;

static bool read_register(void *context, uint32_t offset, uint32_t *value)
{
    assert(context == registers && !(offset & 3) && offset < sizeof(registers));
    if (offset >= 0x8000 && offset < 0x8100) {
        assert(registers[INDEX] == 0x00100000 && (registers[BUSES] >> 8 & 0xffff) == 0x0101);
        ++config_reads;
    }
    if (failed_read && offset == failed_read) {
        failed_read = 0;
        return false;
    }
    *value = registers[offset / 4];
    return true;
}

static bool write_selector(void *context, uint32_t offset, uint32_t value)
{
    assert(context == registers && offset == 0x9000);
    ++writes;
    if (value == 0x00100000 && fail_select) { return false; }
    if (!value && fail_restore) { return false; }
    registers[INDEX] = value;
    return true;
}

static bool injected_write(unsigned sequence, uint32_t offset, uint32_t value)
{
    bool failed = sequence == failed_write;
    if (!failed || failure_lands) { registers[offset / 4] = value; }
    if (sequence == failed_readback_write) { failed_read = offset; }
    return !failed;
}

static bool write_bus_probe(void *context, uint32_t offset, uint32_t value)
{
    assert(context == registers && (offset == BUSES * 4 || offset == INDEX * 4));
    if (offset == BUSES * 4) {
        assert((value & 0xff000000) == 0x5a000000);
        assert((value & 0xffffff) == 0x010100 || !(value & 0xffffff));
        if (drop_link && (value & 0xffffff)) { registers[LINK] &= ~0x20u; }
    } else {
        assert((registers[BUSES] & 0xffffff) == 0x010100);
    }
    return injected_write(++bus_writes, offset, value);
}

static void bus_tests(const struct xhci_observer *bridge)
{
    uint64_t uart = 0x1c00030000ULL;
    registers[LINK] = 0x0003e0b0; /* Pi capture with the bus fields clear. */
    registers[BUSES] = 0x5a000000; /* Preserve the secondary latency byte. */
    registers[INDEX] = 0x02000000;
    static uint32_t before[sizeof(registers) / sizeof(*registers)];
    memcpy(before, registers, sizeof(registers));
    struct rp1_msix result = {0};
    assert(rp1_msix_read_unnumbered(bridge, write_bus_probe, uart, &result) == RP1_PCI_OK);
    assert(result.bus == 1 && result.entries == 61 && bus_writes == 4 && !memcmp(before, registers, sizeof(registers)));

    registers[BUSES] |= 0x100;
    assert(rp1_msix_read_unnumbered(bridge, write_bus_probe, uart, &result) == RP1_PCI_BUS && bus_writes == 4);
    memcpy(registers, before, sizeof(registers));
    registers[0x0c / 4] = 0;
    assert(rp1_msix_read_unnumbered(bridge, write_bus_probe, uart, &result) == RP1_PCI_LINK && bus_writes == 4);
    memcpy(registers, before, sizeof(registers));
    drop_link = true;
    bus_writes = 0;
    unsigned reads = config_reads;
    assert(rp1_msix_read_unnumbered(bridge, write_bus_probe, uart, &result) == RP1_PCI_LINK);
    assert(bus_writes == 2 && config_reads == reads && registers[BUSES] == before[BUSES]);
    drop_link = false;
    memcpy(registers, before, sizeof(registers));

    result.bus = 99;
    assert(rp1_msix_read_unnumbered(bridge, write_bus_probe, uart + 0x100, &result) == RP1_PCI_UART);
    assert(result.bus == 99 && !memcmp(before, registers, sizeof(registers)));
    registers[ENDPOINT] = UINT32_MAX;
    assert(rp1_msix_read_unnumbered(bridge, write_bus_probe, uart, &result) == RP1_PCI_ENDPOINT);
    assert(result.bus == 99 && registers[BUSES] == before[BUSES] && registers[INDEX] == before[INDEX]);
    memcpy(registers, before, sizeof(registers));

    static const enum rp1_pci_result errors[] = {
        RP1_PCI_BUS_SETUP, RP1_PCI_SELECTOR, RP1_PCI_RESTORE, RP1_PCI_BUS_RESTORE};
    for (unsigned i = 1; i <= sizeof(errors) / sizeof(*errors); ++i) {
        for (unsigned fault = 0; fault < 3; ++fault) {
            failed_write = fault < 2 ? i : 0;
            failure_lands = fault == 1;
            failed_readback_write = fault == 2 ? i : 0;
            bus_writes = 0;
            reads = config_reads;
            assert(rp1_msix_read_unnumbered(bridge, write_bus_probe, uart, &result) == errors[i - 1]);
            assert(result.bus == 99 && (i > 2 || config_reads == reads));
            if (i != 4 || fault) { assert(registers[BUSES] == before[BUSES]); }
            if (i != 3 || fault) { assert(registers[INDEX] == before[INDEX]); }
            memcpy(registers, before, sizeof(registers));
        }
    }
    failed_readback_write = 0;
    registers[BUSES] = 0;
    registers[INDEX] = 0;
}

static bool write_window(void *context, uint32_t offset, uint32_t value)
{
    assert(context == registers);
    unsigned reg = offset / 4;
    assert(reg == BAR4 || reg == BAR4 + 1 || reg == REMAP4 || reg == REMAP4 + 1);
    /* Neither address can change while the PCI side is decoding the page. */
    if (reg != BAR4) { assert(!(registers[BAR4] & 31)); }
    if (reg == BAR4 && value) {
        assert(registers[BAR4 + 1] == 0xff && registers[REMAP4] == 0x00130001 && registers[REMAP4 + 1] == 0x10);
    }
    return injected_write(++window_writes, offset, value);
}

static void abort_tests(void)
{
    uintptr_t load = 0x80000;
    struct exception_frame f = {.elr = load, .far = 0x1000128000ULL, .esr = 0x96000010};
    f.x[0] = f.far;
    assert(exception_mmio_abort(&f, load, false));
    assert(!exception_mmio_abort(&f, load + 4, false));
    f.far = 0;
    assert(!exception_mmio_abort(&f, load, false));
    f.esr |= 1u << 10;
    assert(exception_mmio_abort(&f, load, false));
    static const uint32_t unrelated[] = {0x92000010, 0x96000047, 0x96000050, 0x96000090, 0x96000110, 0xbe000000};
    f.far = f.x[0];
    for (unsigned i = 0; i < sizeof(unrelated) / sizeof(*unrelated); ++i) {
        f.esr = unrelated[i];
        assert(!exception_mmio_abort(&f, load, false));
    }
    f.esr = 0x96000050;
    assert(exception_mmio_abort(&f, load, true));
    assert(!exception_mmio_abort(&f, load + 4, true));
    f.esr |= 1u << 7;
    assert(!exception_mmio_abort(&f, load, true));
}

struct vector_fixture {
    struct rp1_msix_bar bar;
    uint32_t words[RP1_MSIX_BAR_BYTES / 4];
    unsigned writes, bad_write, drop_readback, raise_pending;
    bool posted;
};

static bool vector_read(void *context, uint32_t offset, uint32_t *value)
{
    struct vector_fixture *fixture = context;
    assert(!(offset & 3) && offset < sizeof(fixture->words));
    if (fixture->drop_readback && fixture->writes == fixture->drop_readback) {
        fixture->drop_readback = 0;
        return false;
    }
    *value = fixture->words[offset / 4];
    return true;
}

static bool vector_write(void *context, uint32_t offset, uint32_t value)
{
    struct vector_fixture *fixture = context;
    unsigned first = fixture->bar.entry;
    assert(!(offset & 3) && offset >= first && offset < first + 16);
    if (offset != first + 12) { assert(fixture->words[first / 4 + 3] == 1); }
    bool fail = ++fixture->writes == fixture->bad_write;
    if (!fail || fixture->posted) { fixture->words[offset / 4] = value; }
    if (fixture->writes == fixture->raise_pending) {
        fixture->words[fixture->bar.pending_offset / 4] |= fixture->bar.pending_mask;
    }
    return !fail;
}

static void vector_tests(const struct xhci_observer *bridge, const struct rp1_msix *endpoint)
{
    const uint64_t uart = RP1_LIVE_BASE + 0x30000;
    struct rp1_mip mip = {.doorbell = RP1_MIP_DOORBELL, .first_intid = 160, .vectors = 64};
    struct rp1_route gem = {.line = 6, .trigger = 4};
    struct rp1_msix_vector vector;
    assert(rp1_msix_vector_plan(&gem, &mip, &vector) && vector.line == 6 && vector.intid == 166 && vector.data == 6);
    mip.vectors = 8;
    mip.data_offset = 56;
    mip.first_intid = 216;
    assert(rp1_msix_vector_plan(&gem, &mip, &vector) && vector.intid == 222 && vector.data == 62);
    ++mip.data_offset;
    assert(!rp1_msix_vector_plan(&gem, &mip, &vector) && vector.data == 62);
    mip = (struct rp1_mip){.doorbell = RP1_MIP_DOORBELL, .first_intid = 160, .vectors = 64};
    assert(rp1_msix_vector_plan(&gem, &mip, &vector));

    struct rp1_msix_bar bar;
    assert(
        rp1_msix_bar_address(bridge, endpoint, 36, uart, &bar) && bar.entry == 36 * 16 &&
        bar.pending_offset == 0x2004 && bar.pending_mask == (1u << 4));
    assert(
        rp1_msix_bar_address(bridge, endpoint, vector.line, uart, &bar) && bar.cpu == 0x1c00400000ULL &&
        bar.entry == 6 * 16 && bar.pending_offset == 0x2000 && bar.pending_mask == (1u << 6));
    struct rp1_msix malformed = *endpoint;
    malformed.pba_bus = malformed.table_bus + 32;
    assert(!rp1_msix_bar_address(bridge, &malformed, 6, uart, &bar));
    malformed.table_bus = 0;
    malformed.pba_bus = 0x2000;
    assert(!rp1_msix_bar_address(bridge, &malformed, 6, uart, &bar));
    assert(!rp1_msix_bar_address(bridge, endpoint, endpoint->entries, uart, &bar));

    static struct vector_fixture fixture;
    const struct xhci_observer io = {vector_read, &fixture, RP1_MSIX_BAR_BYTES};
    fixture.bar = bar;
    uint32_t *entry = fixture.words + bar.entry / 4;
    uint32_t *pending = fixture.words + bar.pending_offset / 4;
    entry[-1] = 0x5a5a5a5a;
    entry[0] = UINT32_MAX;
    entry[1] = 1;
    entry[2] = UINT32_MAX;
    entry[4] = 0xa5a5a5a5;
    *pending = 1;
    static uint32_t before[RP1_MSIX_BAR_BYTES / 4];
    memcpy(before, fixture.words, sizeof(before));
    assert(rp1_msix_vector_test(&io, vector_write, &bar, &vector) == RP1_VECTOR_OK);
    assert(fixture.writes == 8 && !memcmp(before, fixture.words, sizeof(before)));

    fixture.writes = 0;
    *pending |= bar.pending_mask;
    assert(rp1_msix_vector_test(&io, vector_write, &bar, &vector) == RP1_VECTOR_BUSY && !fixture.writes);
    *pending = 1;
    entry[3] = 2;
    assert(rp1_msix_vector_test(&io, vector_write, &bar, &vector) == RP1_VECTOR_BUSY && !fixture.writes);
    entry[3] = 0;
    for (unsigned step = 1; step <= 8; ++step) {
        for (unsigned fault = 0; fault < 3; ++fault) {
            fixture.writes = 0;
            fixture.bad_write = fault < 2 ? step : 0;
            fixture.posted = fault == 1;
            fixture.drop_readback = fault == 2 ? step : 0;
            bool failed_restore = step >= 5 && (step == 8 || fault != 1);
            enum rp1_msix_vector_result status = rp1_msix_vector_test(&io, vector_write, &bar, &vector);
            assert(status == (step < 5 ? RP1_VECTOR_IO : failed_restore ? RP1_VECTOR_RESTORE : RP1_VECTOR_OK));
            if (failed_restore) {
                assert(entry[3] == (step < 8 || !fault));
            } else {
                assert(!memcmp(before, fixture.words, sizeof(before)));
            }
            memcpy(fixture.words, before, sizeof(before));
        }
    }
    fixture.bad_write = fixture.drop_readback = fixture.writes = 0;
    fixture.raise_pending = 7;
    assert(rp1_msix_vector_test(&io, vector_write, &bar, &vector) == RP1_VECTOR_RESTORE && fixture.writes == 7);
    assert(entry[3] == 1 && *pending == (1u | bar.pending_mask));
}

static void window_tests(const struct xhci_observer *bridge, const struct rp1_msix *endpoint)
{
    struct rp1_mip_window window;
    assert(rp1_mip_aperture_read(bridge, &window) == RP1_MIP_UNMAPPED && window.vacant_bar == 4);
    registers[BAR4 + 1] = 0xff; /* Disabled with stale state is never selected. */
    assert(rp1_mip_aperture_read(bridge, &window) == RP1_MIP_UNMAPPED && window.vacant_bar == 5);
    registers[BAR4 + 1] = 0;
    registers[0x4034 / 4] = 21; /* Active firmware identity DMA BAR2, 64 GiB. */
    registers[0x40b4 / 4] = 1;

    registers[0x402c / 4] = 0xfffff01c;
    registers[0x4030 / 4] = 0xff;
    registers[0x40ac / 4] = 0x00130001;
    registers[0x40b0 / 4] = 0x10;
    assert(rp1_mip_aperture_read(bridge, &window) == RP1_MIP_MAPPED && window.mapped_bar == 1 && !window.vacant_bar);
    unsigned used_bar = 0;
    assert(rp1_mip_aperture_test(bridge, write_window, endpoint, &used_bar) == RP1_MIP_TEST_REFUSED && !used_bar);
    registers[BAR4] = 0xffff0001;
    registers[BAR4 + 1] = 0xff;
    registers[REMAP4] = 1;
    assert(rp1_mip_aperture_read(bridge, &window) == RP1_MIP_CONFLICT && !window.mapped_bar && !window.vacant_bar);
    registers[BAR4] = registers[BAR4 + 1] = registers[REMAP4] = 0;
    registers[0x40ac / 4] &= ~1u;
    assert(rp1_mip_aperture_read(bridge, &window) == RP1_MIP_CONFLICT);
    registers[0x402c / 4] = 0;

    registers[0x4044 / 4] = 0xfffffffdu;
    registers[0x4048 / 4] = 0xff;
    assert(rp1_mip_aperture_read(bridge, &window) == RP1_MIP_CONFLICT && !window.vacant_bar);
    registers[0x4044 / 4] &= ~1u;
    assert(rp1_mip_aperture_read(bridge, &window) == RP1_MIP_UNMAPPED);
    registers[BAR4] = 22;
    assert(rp1_mip_aperture_read(bridge, &window) == RP1_MIP_UNAVAILABLE);
    registers[BAR4] = 0xd01c;
    registers[BAR4 + 1] = 0;
    assert(rp1_mip_aperture_read(bridge, &window) == RP1_MIP_UNMAPPED && window.vacant_bar == 5);
    registers[BAR4] = 0xd03c;
    assert(rp1_mip_aperture_read(bridge, &window) == RP1_MIP_UNAVAILABLE);
    registers[BAR4] = 0;
    failed_read = 0x410c + 8 * 6 + 4;
    assert(rp1_mip_aperture_read(bridge, &window) == RP1_MIP_UNAVAILABLE);
    failed_read = 0;
    for (unsigned i = 0; i < 7; ++i) { registers[REMAP4 + i * 2] = 1; }
    assert(rp1_mip_aperture_read(bridge, &window) == RP1_MIP_UNMAPPED && !window.vacant_bar);
    assert(rp1_mip_aperture_test(bridge, write_window, endpoint, &used_bar) == RP1_MIP_TEST_REFUSED && !used_bar);
    for (unsigned i = 0; i < 7; ++i) { registers[REMAP4 + i * 2] = 0; }

    struct rp1_msix active = *endpoint;
    active.msi_enabled = true;
    assert(rp1_mip_aperture_test(bridge, write_window, &active, &used_bar) == RP1_MIP_TEST_REFUSED);
    active.msi_enabled = false;
    active.control |= 0x8000;
    assert(rp1_mip_aperture_test(bridge, write_window, &active, &used_bar) == RP1_MIP_TEST_REFUSED && !window_writes);

    static uint32_t before[sizeof(registers) / sizeof(*registers)];
    memcpy(before, registers, sizeof(registers));
    assert(rp1_mip_aperture_test(bridge, write_window, endpoint, &used_bar) == RP1_MIP_TEST_OK);
    assert(used_bar == 4 && window_writes == 8 && !memcmp(before, registers, sizeof(registers)));
    for (unsigned i = 1; i <= 4; ++i) {
        failed_write = i;
        for (unsigned landed = 0; landed <= 1; ++landed) {
            window_writes = 0;
            failure_lands = landed;
            assert(rp1_mip_aperture_test(bridge, write_window, endpoint, &used_bar) == RP1_MIP_TEST_SETUP);
            assert(!memcmp(before, registers, sizeof(registers)));
        }
    }
    failure_lands = false;
    failed_write = 5;
    window_writes = 0;
    assert(rp1_mip_aperture_test(bridge, write_window, endpoint, &used_bar) == RP1_MIP_TEST_RESTORE);
    assert(window_writes == 5 && rp1_mip_aperture_read(bridge, &window) == RP1_MIP_MAPPED && window.mapped_bar == 4);
    memcpy(registers, before, sizeof(registers));
    for (unsigned i = 6; i <= 8; ++i) {
        failed_write = i;
        window_writes = 0;
        assert(rp1_mip_aperture_test(bridge, write_window, endpoint, &used_bar) == RP1_MIP_TEST_RESTORE);
        assert(
            window_writes == 8 && rp1_mip_aperture_read(bridge, &window) == RP1_MIP_UNMAPPED && window.vacant_bar == 5);
        memcpy(registers, before, sizeof(registers));
    }

    failed_write = 0;
    failed_readback_write = 4;
    window_writes = 0;
    assert(rp1_mip_aperture_test(bridge, write_window, endpoint, &used_bar) == RP1_MIP_TEST_SETUP);
    assert(!memcmp(before, registers, sizeof(registers)));
    failed_readback_write = 5;
    window_writes = 0;
    assert(rp1_mip_aperture_test(bridge, write_window, endpoint, &used_bar) == RP1_MIP_TEST_RESTORE);
    assert(window_writes == 5 && !registers[BAR4] && registers[REMAP4] == 0x00130001);
    memcpy(registers, before, sizeof(registers));
}

int main(void)
{
    const struct xhci_observer bridge = {read_register, registers, sizeof(registers)};
    registers[0x4068 / 4] = 0xb0;
    registers[0x18 / 4] = 0x010100;
    registers[ENDPOINT] = 0x00011de4;
    registers[ENDPOINT + 1] = 0x00100006;
    registers[ENDPOINT + 0x10 / 4] = 0x00400000;
    registers[ENDPOINT + 0x14 / 4] = 0;
    registers[ENDPOINT + 0x34 / 4] = 0x40;
    registers[ENDPOINT + 0x40 / 4] = 0x5010;
    registers[ENDPOINT + 0x50 / 4] = 0x403c0011;
    registers[ENDPOINT + 0x58 / 4] = 0x2000;
    struct rp1_pci_header root;
    struct rp1_msix out = {0};
    assert(rp1_msix_read(&bridge, write_selector, &root, &out) == RP1_PCI_OK && writes == 2 && !registers[INDEX]);
    assert(out.bus == 1 && out.capability == 0x50 && out.entries == 61 && out.control == 0x403c);
    assert(out.peripheral_bus == 0 && out.table_bus == 0x00400000 && out.pba_bus == 0x00402000);
    assert(root.link == 0xb0 && root.buses == 0x010100);
    registers[0x4068 / 4] = 0x30;
    registers[0x0c / 4] = 0x00010000;
    assert(rp1_msix_read(&bridge, write_selector, &root, &out) == RP1_PCI_OK && writes == 4 && !registers[INDEX]);

    registers[ENDPOINT + 0x40 / 4] = 0x00015005;
    struct rp1_msix active;
    assert(rp1_msix_read(&bridge, write_selector, &root, &active) == RP1_PCI_OK && active.msi_enabled);
    registers[ENDPOINT + 0x40 / 4] = 0x5010;

    registers[ENDPOINT + 0x40 / 4] = 0x4010;
    assert(rp1_msix_read(&bridge, write_selector, &root, &out) == RP1_PCI_CAPABILITY && !registers[INDEX]);
    registers[ENDPOINT + 0x40 / 4] = 0x5010;
    registers[ENDPOINT + 0x58 / 4] = 0x100;
    assert(rp1_msix_read(&bridge, write_selector, &root, &out) == RP1_PCI_CAPABILITY && !registers[INDEX]);
    registers[ENDPOINT + 0x58 / 4] = 0x2001;
    assert(rp1_msix_read(&bridge, write_selector, &root, &out) == RP1_PCI_CAPABILITY && !registers[INDEX]);
    registers[ENDPOINT + 0x58 / 4] = 0x4000;
    assert(rp1_msix_read(&bridge, write_selector, &root, &out) == RP1_PCI_CAPABILITY && !registers[INDEX]);
    registers[ENDPOINT + 0x58 / 4] = 0x2000;
    registers[ENDPOINT] = 0xffffffff;
    assert(rp1_msix_read(&bridge, write_selector, &root, &out) == RP1_PCI_ENDPOINT && !registers[INDEX]);
    registers[ENDPOINT] = 0x00011de4;
    unsigned reads = config_reads;
    fail_select = true;
    assert(
        rp1_msix_read(&bridge, write_selector, &root, &out) == RP1_PCI_SELECTOR && config_reads == reads &&
        !registers[INDEX]);
    fail_select = false;
    fail_restore = true;
    assert(rp1_msix_read(&bridge, write_selector, &root, &out) == RP1_PCI_RESTORE && registers[INDEX] == 0x100000);
    registers[INDEX] = 0;
    fail_restore = false;
    registers[0x4068 / 4] = 0xa0;
    unsigned prior = writes;
    assert(rp1_msix_read(&bridge, write_selector, &root, &out) == RP1_PCI_LINK && writes == prior && out.entries == 61);
    assert(root.link == 0xa0 && root.header == 0x00010000 && root.buses == 0x010100);
    registers[0x4068 / 4] = 0x30;
    registers[0x0c / 4] = 0;
    assert(rp1_msix_read(&bridge, write_selector, &root, &out) == RP1_PCI_LINK && writes == prior);
    registers[0x0c / 4] = 0x00010000;
    registers[0x18 / 4] = 0;
    assert(rp1_msix_read(&bridge, write_selector, &root, &out) == RP1_PCI_BUS && writes == prior && root.buses == 0);

    registers[0x4070 / 4] = 0x00f00000;
    registers[0x4080 / 4] = 0x1c;
    registers[0x4084 / 4] = 0x1c;
    uint64_t cpu = 42;
    assert(rp1_pci_cpu_address(&bridge, 0x30000, 0x100, &cpu) && cpu == 0x1c00030000ULL);
    assert(rp1_pci_cpu_address(&bridge, out.table_bus, out.entries * 16, &cpu) && cpu == 0x1c00400000ULL);
    assert(!rp1_pci_cpu_address(&bridge, 0xfffff0, 32, &cpu) && cpu == 0x1c00400000ULL);
    vector_tests(&bridge, &out);
    bus_tests(&bridge);
    registers[0x4074 / 4] = 0x00400000;
    registers[0x4088 / 4] = 0x1f;
    registers[0x408c / 4] = 0x1f;
    assert(!rp1_pci_cpu_address(&bridge, out.table_bus, out.entries * 16, &cpu));

    window_tests(&bridge, &out);
    abort_tests();
    puts("PASS: RP1 bridge diagnostics, PCI selector restoration, MSI-X capability and doorbell mapping.");
    puts("PASS: temporary RP1 numbering, link and BAR validation, rollback and exact MMIO abort classification.");
    puts("PASS: RP1 MSI-X vector planning, pending checks, masked programming and rollback at each write.");
    puts("PASS: RP1 MIP conflict detection, temporary mapping and rollback at every write.");
    return 0;
}
