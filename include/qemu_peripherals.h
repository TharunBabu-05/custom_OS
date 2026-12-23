#ifndef OS_QEMU_PERIPHERALS_H
#define OS_QEMU_PERIPHERALS_H
#include "block.h"
#include "ramfs.h"
static inline bool qemu_command_is(const char *line, const char *name)
{
    while (*name && *name == *line) {
        ++name;
        ++line;
    }
    return !*name && !*line;
}
struct block_device;
bool qemu_nvme_attach(uintptr_t, unsigned, struct block_device *);
bool qemu_nvme_detach(unsigned);
bool qemu_nvme_fault(unsigned);
const struct block_device *qemu_md_device(void);
bool qemu_md_command(const char *, uintptr_t);
bool qemu_nvme_command(const char *, uintptr_t dtb);
bool qemu_audio_command(const char *, uintptr_t dtb);
bool qemu_audio_streaming(void);
size_t qemu_audio_room(void);
bool qemu_audio_write(const void *, size_t);
bool qemu_audio_capturing(void);
size_t qemu_audio_capture_avail(void);
bool qemu_audio_read(void *, size_t);
bool qemu_audio_capture_start(void);
bool qemu_audio_capture_stop(void);
bool qemu_audio_info_snapshot(uint32_t *streaming, uint32_t *capturing, uint32_t *tx_room, uint32_t *rx_avail);
void qemu_audio_service(void);
bool qemu_input_start(void);
int qemu_input_getc(void);
#endif
