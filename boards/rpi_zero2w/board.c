/* Raspberry Pi Zero 2 W (BCM2710A1 / BCM2837 Cortex-A53) board profile. */
#include "board.h"
#include "console.h"
#include "dt_property.h"

enum {
    BCM283X_PL011_BASE = 0x3f201000UL,
    BCM283X_PL011_CLOCK = 48000000U,
    BCM283X_RAM_LIMIT = 0x1c000000ULL
};

bool board_init(struct board_info *info, uintptr_t dtb)
{
    uint64_t ram_base = 0;
    uint64_t ram_size = BCM283X_RAM_LIMIT;
    bool ram_known = true;

    if (dtb && !(dtb & 7u)) {
        struct board_info dt_info = {0};
        if (fdt_read_board((const void *)dtb, 0x200000, &dt_info)) {
            if (dt_info.ram_known && dt_info.ram_size && dt_info.ram_base == 0 &&
                dt_info.ram_size <= 0x3f000000ULL) {
                ram_size = dt_info.ram_size;
            }
        }
    }

    *info = (struct board_info){
        .name = "rpi_zero2w",
        .uart_base = BCM283X_PL011_BASE,
        .uart_clock = BCM283X_PL011_CLOCK,
        .ram_base = ram_base,
        .ram_size = ram_size,
        .ram_known = ram_known
    };
    return uart_init(info->uart_base, info->uart_clock, 115200);
}
