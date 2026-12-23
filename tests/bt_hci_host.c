#include "bt_hci.h"
#include "console.h"
#include "cpu.h"
#include "mmu.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

void console_putc(char c) { (void)c; }
void console_write(const char *s) { (void)s; }
void console_hex(uint64_t v) { (void)v; }
void console_u64(uint64_t v) { (void)v; }
bool mmu_dma_compatible(void) { return true; }
uint64_t timer_ticks(void) { return 0; }
uint64_t timer_frequency(void) { return 1000000ULL; }

struct mock_uart {
    uint8_t tx[64], rx[128];
    size_t tx_n, rx_i, rx_n;
    uint64_t ticks;
    bool fail_tx;
    bool scan_peer, malformed_report;
    size_t command_start;
};
static bool m_tx(void *ctx, uint8_t b)
{
    struct mock_uart *m = ctx;
    if (m->fail_tx || m->tx_n >= sizeof(m->tx)) { return false; }
    m->tx[m->tx_n++] = b;
    if (m->scan_peer && m->tx_n - m->command_start >= 4) {
        const uint8_t *command = m->tx + m->command_start;
        if (m->tx_n - m->command_start == 4u + command[3]) {
            const uint8_t complete[] = {4, 0x0e, 4, 1, command[1], command[2], 0};
            memcpy(m->rx, complete, sizeof(complete));
            m->rx_i = 0;
            m->rx_n = sizeof(complete);
            if (command[1] == 0x0c && command[2] == 0x20 && command[3] == 2 && command[4] == 1) {
                const uint8_t report[] = {4, 0x3e, 13, 2, 1, 0, 0, 1, 2, 3, 4, 5, 6, 1, 0xab, 0xc0};
                memcpy(m->rx + m->rx_n, report, sizeof(report));
                if (m->malformed_report) { m->rx[m->rx_n + 13] = 32; }
                m->rx_n += sizeof(report);
            }
            m->command_start = m->tx_n;
        }
    }
    return true;
}
static bool m_rx(void *ctx, uint8_t *out)
{
    struct mock_uart *m = ctx;
    if (m->rx_i >= m->rx_n) { return false; }
    *out = m->rx[m->rx_i++];
    return true;
}
static uint64_t m_ticks(void *ctx) { return ++((struct mock_uart *)ctx)->ticks; }

int main(int argc, char **argv)
{
    assert(argc == 2);
    FILE *f = fopen(argv[1], "rb");
    assert(f);
    static unsigned char dtb[128 * 1024];
    size_t n = fread(dtb, 1, sizeof(dtb), f);
    assert(n > 40 && feof(f));
    fclose(f);

    struct bt_uart_desc desc;
    assert(bt_hci_discover("rpi5", dtb, n, &desc));
    assert(
        desc.found && desc.enabled && desc.uart_base == 0x107d50c000ULL && desc.clock_hz == 96000000u &&
        desc.max_speed == 3000000u && desc.irq_intid == 308u && desc.gpio_base == 0x107d508500ULL &&
        desc.shutdown_pin == 29u && desc.pinctrl_base == 0x107d504100ULL && desc.reg_shift == 2);
    assert(!bt_hci_discover("qemu_virt", dtb, n, &desc));
    assert(!bt_hci_discover("rpi5", dtb, 40u, &desc));

    uint8_t frame[16];
    size_t flen = 0;
    assert(bt_h4_build_command(BT_HCI_OP_RESET, NULL, 0u, frame, sizeof(frame), &flen));
    assert(flen == 4u && frame[0] == BT_H4_CMD && frame[1] == 0x03u && frame[2] == 0x0cu && frame[3] == 0u);

    struct bt_h4_rx rx;
    bt_h4_rx_reset(&rx);
    assert(bt_h4_rx_feed(&rx, 0x99u) == BT_HCI_FRAMING);
    const uint8_t acl[] = {BT_H4_ACL, 0x01u, 0x20u, 0x03u, 0x00u, 0xaa, 0xbb, 0xcc};
    for (size_t i = 0; i < sizeof(acl); ++i) { assert(bt_h4_rx_feed(&rx, acl[i]) == BT_HCI_OK); }
    assert(rx.complete && rx.len == sizeof(acl) && rx.buf[7] == 0xcc);
    const uint8_t huge[] = {BT_H4_ACL, 0x01u, 0x20u, 0x40u, 0x02u};
    for (size_t i = 0; i < 4; ++i) { assert(bt_h4_rx_feed(&rx, huge[i]) == BT_HCI_OK); }
    assert(bt_h4_rx_feed(&rx, huge[4]) == BT_HCI_OVERFLOW);

    struct mock_uart u = {0};
    const uint8_t reset_reply[] = {BT_H4_EVT, 0x01u,
                                   0x01u,     0x55u, /* unrelated event skipped safely */
                                   BT_H4_EVT, BT_HCI_EVT_CMD_COMPLETE,
                                   4u,        1u,
                                   0x03u,     0x0cu,
                                   0x00u};
    memcpy(u.rx, reset_reply, sizeof(reset_reply));
    u.rx_n = sizeof(reset_reply);
    const struct bt_uart_io io = {&u, m_tx, m_rx, m_ticks, 1000000ULL};
    assert(bt_hci_cmd_sync(&io, BT_HCI_OP_RESET, NULL, 0u, NULL, 0u, NULL) == BT_HCI_OK);
    assert(u.tx_n == 4u && u.tx[1] == 0x03u && u.tx[2] == 0x0cu);

    u = (struct mock_uart){0};
    const uint8_t ver_reply[] = {
        BT_H4_EVT, BT_HCI_EVT_CMD_COMPLETE, 12u, 1u, 0x01u, 0x10u, 0x00u, 9u, 0xefu, 0xbeu, 9u, 0x0fu, 0x00u, 0x11u,
        0x22u};
    memcpy(u.rx, ver_reply, sizeof(ver_reply));
    u.rx_n = sizeof(ver_reply);
    struct bt_hci_version ver = {0};
    assert(
        bt_hci_read_version(&io, &ver) == BT_HCI_OK && ver.manufacturer == 0x000fu && ver.hci_revision == 0xbeefu &&
        ver.lmp_subversion == 0x2211u);

    u = (struct mock_uart){0};
    const uint8_t bd_reply[] = {
        BT_H4_EVT, BT_HCI_EVT_CMD_COMPLETE, 10u, 1u, 0x09u, 0x10u, 0x00u, 0x11u, 0x22u, 0x33u, 0x44u, 0x55u, 0x66u};
    memcpy(u.rx, bd_reply, sizeof(bd_reply));
    u.rx_n = sizeof(bd_reply);
    uint8_t bd[6] = {0};
    assert(bt_hci_read_bd_addr(&io, bd) == BT_HCI_OK && bd[0] == 0x11u && bd[5] == 0x66u);

    u = (struct mock_uart){.fail_tx = true};
    assert(bt_hci_cmd_sync(&io, BT_HCI_OP_RESET, NULL, 0u, NULL, 0u, NULL) == BT_HCI_IO);
    u = (struct mock_uart){0};
    assert(bt_hci_cmd_sync(&io, BT_HCI_OP_RESET, NULL, 0u, NULL, 0u, NULL) == BT_HCI_TIMEOUT);
    /* A continuous stream of unrelated events cannot extend the deadline. */
    u = (struct mock_uart){0};
    memcpy(u.rx, reset_reply, sizeof(reset_reply));
    u.rx_n = sizeof(reset_reply);
    const struct bt_uart_io short_io = {&u, m_tx, m_rx, m_ticks, 8u};
    assert(bt_hci_cmd_sync(&short_io, BT_HCI_OP_RESET, NULL, 0u, NULL, 0u, NULL) == BT_HCI_TIMEOUT);
    assert(u.rx_i == 3u);

    const struct bt_uart_io scan_io = {&u, m_tx, m_rx, m_ticks, 1000u};
    unsigned reports = 0;
    u = (struct mock_uart){.scan_peer = true};
    assert(bt_hci_passive_scan(&scan_io, 1, &reports) == BT_HCI_OK && reports == 1);
    assert(u.tx_n == 23 && u.tx[17] == 1 && u.tx[18] == 0x0c && u.tx[21] == 0 && u.tx[22] == 0);
    u = (struct mock_uart){.scan_peer = true, .malformed_report = true};
    assert(bt_hci_passive_scan(&scan_io, 1, &reports) == BT_HCI_PROTOCOL && reports == 0);
    assert(u.tx_n == 23 && u.tx[21] == 0 && u.tx[22] == 0);

    puts(
        "PASS: BCM43455 DT discovery, H4 framing, command sync, version/BD_ADDR, passive scan, disable and fault tests.");
    return 0;
}
