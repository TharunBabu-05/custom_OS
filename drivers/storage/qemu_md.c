#include "qemu_peripherals.h"
#include "md_block.h"
#include "console.h"
#include "kfile.h"
#include "vfs.h"

static struct md_block md;
const struct block_device *qemu_md_device(void) { return md.device.read ? &md.device : NULL; }

bool qemu_md_command(const char *line, uintptr_t dtb)
{
    bool mirror = qemu_command_is(line, "md mirror"), stripe = qemu_command_is(line, "md stripe");
    if (mirror || stripe) {
        if (md.device.read) {
            console_write("md0 is already assembled.\n");
            return true;
        }
        struct block_device members[2];
        if (!qemu_nvme_attach(dtb, 0, &members[0])) {
            console_write("Cannot attach NVMe member zero.\n");
            return true;
        }
        if (!qemu_nvme_attach(dtb, 1, &members[1])) {
            (void)qemu_nvme_detach(0);
            console_write("Cannot attach NVMe member one.\n");
            return true;
        }
        if (!md_block_init(&md, mirror ? MD_MIRROR : MD_STRIPE, &members[0], &members[1], 8)) {
            (void)qemu_nvme_detach(1);
            (void)qemu_nvme_detach(0);
            console_write("Invalid member geometry.\n");
        } else {
            console_write(
                mirror ? "md0 mirror assembled from member zero; rebuild member one before use as a pair.\n"
                       : "md0 stripe assembled.\n");
        }
        return true;
    }
    if (qemu_command_is(line, "md status")) {
        if (md.device.read) {
            console_write("md0 sectors=");
            console_u64(md.device.sectors);
            console_write(" online_mask=");
            console_u64(md.online);
            console_write("\n");
        } else {
            console_write("md0 inactive.\n");
        }
        return true;
    }
    bool zero = qemu_command_is(line, "md rebuild 0");
    if (zero || qemu_command_is(line, "md rebuild 1")) {
        enum block_result r = md_block_rebuild(&md, zero ? 0 : 1);
        console_write(r == BLOCK_OK ? "md0 rebuild flushed.\n" : "md0 rebuild refused or failed.\n");
        return true;
    }
    zero = qemu_command_is(line, "md fault 0");
    if (zero || qemu_command_is(line, "md fault 1")) {
        if (md.device.read && qemu_nvme_fault(zero ? 0 : 1)) {
            console_write("md0 member I/O fault armed.\n");
        } else {
            console_write("md0 member unavailable.\n");
        }
        return true;
    }
    if (qemu_command_is(line, "md stop")) {
        if (!md.device.read || kfile_path_busy("/dev/md0", false) || vfs_mounted_aux(VFS_ISO)) {
            console_write("md0 inactive or in use.\n");
            return true;
        }
        enum block_result r = block_flush(&md.device);
        bool first = qemu_nvme_detach(0), second = qemu_nvme_detach(1);
        if (first && second) {
            md = (struct md_block){0};
        } else {
            md.online = 0;
        }
        console_write(r == BLOCK_OK && first && second ? "md0 stopped.\n" : "md0 stopped with errors.\n");
        return true;
    }
    if (!qemu_command_is(line, "md")) { return false; }
    console_write("md mirror|stripe|status|rebuild 0|rebuild 1|stop\n");
    return true;
}
