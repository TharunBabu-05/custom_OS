#ifndef OS_WATCHDOG_H
#define OS_WATCHDOG_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

enum watchdog_kind { WATCHDOG_NONE = 0, WATCHDOG_SBSA_GWDT, WATCHDOG_BCM2712_PM };

struct watchdog_desc {
    enum watchdog_kind kind;
    uint64_t control_base, refresh_base, control_span, refresh_span;
    unsigned irq_intid;
    uint32_t default_timeout_sec;
};

struct watchdog_io {
    void *context;
    uint32_t (*read32)(void *context, uint64_t base, unsigned offset);
    void (*write32)(void *context, uint64_t base, unsigned offset, uint32_t value);
    uint64_t (*ticks)(void *context);
    uint64_t hz;
};

struct watchdog_state {
    struct watchdog_desc desc;
    struct watchdog_io io;
    bool initialized, armed, barked;
    uint32_t timeout_ms, last_wcs, last_rstc;
    uint64_t feeds, barks;
};

bool watchdog_discover(const char *board, const void *dtb, size_t bytes, struct watchdog_desc *out);
bool watchdog_hw_arm(struct watchdog_state *, uint32_t timeout_ms);
bool watchdog_hw_feed(struct watchdog_state *);
bool watchdog_hw_disarm(struct watchdog_state *);
bool watchdog_hw_ack(void *context);

void watchdog_setup(const char *board, uintptr_t dtb);
void watchdog_disarm_on_shutdown(void);
bool watchdog_command(const char *line);
#endif
