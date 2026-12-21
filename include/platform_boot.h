#ifndef OUROS_PLATFORM_BOOT_H
#define OUROS_PLATFORM_BOOT_H
#include "memory.h"

struct platform_boot {
    const char *profile, *firmware, *console_bus, *media, *table_kind;
    uint64_t console_address;
    struct memory_range table;
    const struct memory_map *memory;
};

typedef void (*platform_emit)(const char *);
bool platform_boot_valid(const struct platform_boot *);
bool platform_boot_arena(const struct platform_boot *,struct memory_range);
void platform_boot_report(platform_emit,const struct platform_boot *);
void platform_memory_report(platform_emit);
void platform_device_report(platform_emit,const char *bus,uint64_t address,
                            uint32_t vendor,uint32_t device,const char *driver);

enum platform_result { PLATFORM_SKIP, PLATFORM_PASS, PLATFORM_FAIL };
struct platform_ops {
    uint64_t (*clock)(void);
    bool (*timer_irq)(void);
    bool (*permissions)(void);
    enum platform_result (*ipi)(void);
    void (*shutdown)(void *);
};
/* The timer callback runs a bounded delivery check. IPI may be unavailable on
 * single-core profiles. Shutdown is invoked separately after storage is idle. */
bool platform_bringup(platform_emit,const struct platform_ops *);
static inline void platform_shutdown(platform_emit emit,void (*request)(void *),void *context)
{
    emit("PLATFORM_CHECK_V1 shutdown=REQUESTED\n");
    request(context);
}
#endif
