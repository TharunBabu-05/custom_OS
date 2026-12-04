#include "ourhv.h"
#include "console.h"
#include "irq.h"

extern int ourhv_run(void);
static bool available;

void ourhv_init(unsigned long boot_el) { available=boot_el==2; }

bool ourhv_command(const char *line)
{
    const char *name="hvtest";
    while (*name && *line==*name) { ++line;++name; }
    if (*line || *name) { return false; }
    if (!available) {
        console_write("OurHV requires QEMU virtualization=on and an EL2 boot.\n");
        return true;
    }
    uint64_t flags=irq_save();
    int result=ourhv_run();
    irq_restore(flags);
    console_write(result==1 ? "PASS: OurHV guest boot, stage-2 RAM, HVC, trapped MMIO and unmapped IPA.\n" :
                             "FAIL: OurHV guest stopped before completing its probe.\n");
    return true;
}
