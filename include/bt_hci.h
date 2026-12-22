#ifndef OS_BT_HCI_H
#define OS_BT_HCI_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

enum bt_h4_type {
    BT_H4_CMD=0x01u,
    BT_H4_ACL=0x02u,
    BT_H4_SCO=0x03u,
    BT_H4_EVT=0x04u
};

enum bt_hci_result {
    BT_HCI_OK=0,
    BT_HCI_ARG,
    BT_HCI_TIMEOUT,
    BT_HCI_FRAMING,
    BT_HCI_OVERFLOW,
    BT_HCI_PROTOCOL,
    BT_HCI_IO,
    BT_HCI_BUSY,
    BT_HCI_RESTORE
};

enum {
    BT_HCI_OP_RESET=0x0c03u,
    BT_HCI_OP_READ_LOCAL_VERSION=0x1001u,
    BT_HCI_OP_READ_BD_ADDR=0x1009u,
    BT_HCI_OP_LE_SCAN_PARAMETERS=0x200bu,
    BT_HCI_OP_LE_SCAN_ENABLE=0x200cu,
    BT_HCI_EVT_CMD_COMPLETE=0x0eu,
    BT_HCI_EVT_NUM_PACKETS=0x13u,
    BT_H4_MAX_FRAME=264u
};

struct bt_uart_desc {
    bool found,enabled,auto_flow,gpio_active_high;
    uint64_t uart_base,uart_span,gpio_base,gpio_span,pinctrl_base;
    uint32_t clock_hz,max_speed,irq_intid,reg_shift;
    unsigned shutdown_pin;
};

struct bt_hci_version {
    uint8_t hci_version,lmp_version;
    uint16_t hci_revision,manufacturer,lmp_subversion;
};

struct bt_h4_rx {
    uint8_t buf[BT_H4_MAX_FRAME];
    size_t len,expected;
    bool complete,error;
};

struct bt_uart_io {
    void *context;
    bool (*tx_byte)(void *context,uint8_t byte);
    bool (*rx_byte)(void *context,uint8_t *out);
    uint64_t (*ticks)(void *context);
    uint64_t hz;
};

bool bt_hci_discover(const char *board,const void *dtb,size_t bytes,struct bt_uart_desc *out);

bool bt_h4_build_command(uint16_t opcode,const uint8_t *params,uint8_t param_len,
                         uint8_t *frame,size_t cap,size_t *out_len);
void bt_h4_rx_reset(struct bt_h4_rx *);
enum bt_hci_result bt_h4_rx_feed(struct bt_h4_rx *,uint8_t byte);

enum bt_hci_result bt_hci_cmd_sync(const struct bt_uart_io *io,uint16_t opcode,
                                   const uint8_t *params,uint8_t param_len,
                                   uint8_t *reply,size_t reply_cap,size_t *reply_len);
enum bt_hci_result bt_hci_read_version(const struct bt_uart_io *io,struct bt_hci_version *out);
enum bt_hci_result bt_hci_read_bd_addr(const struct bt_uart_io *io,uint8_t addr[6]);
enum bt_hci_result bt_hci_passive_scan(const struct bt_uart_io *,unsigned seconds,unsigned *reports);
const char *bt_hci_error(enum bt_hci_result);

void bt_hci_setup(const char *board,uintptr_t dtb);
bool bt_hci_command(const char *line);
#endif
